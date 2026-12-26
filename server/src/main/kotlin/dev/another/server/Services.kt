package dev.another.server

import android.annotation.SuppressLint
import android.content.ClipData
import android.content.Intent
import android.graphics.Rect
import android.hardware.display.DisplayManager
import android.hardware.display.VirtualDisplay
import android.os.Binder
import android.os.Build
import android.os.Handler
import android.os.HandlerThread
import android.os.IBinder
import android.os.Parcel
import android.view.InputEvent
import android.view.Surface
import java.lang.reflect.Method
import java.lang.reflect.Proxy

/** Hidden system services reached by reflection, as scrcpy does (Apache-2.0, Genymobile). */
@SuppressLint("PrivateApi,DiscouragedPrivateApi")
object Services {
    private val getService: Method =
        Class.forName("android.os.ServiceManager").getDeclaredMethod("getService", String::class.java)

    fun get(name: String, type: String): Any {
        val binder = getService.invoke(null, name) as IBinder
        return Class.forName("$type\$Stub").getMethod("asInterface", IBinder::class.java).invoke(null, binder)!!
    }
}

data class DisplayInfo(val width: Int, val height: Int, val rotation: Int, val layerStack: Int)

@SuppressLint("PrivateApi,DiscouragedPrivateApi")
object Displays {
    private val global: Any by lazy {
        Class.forName("android.hardware.display.DisplayManagerGlobal").getDeclaredMethod("getInstance").invoke(null)!!
    }

    @Volatile
    var current: DisplayInfo? = null
        private set

    fun refresh(displayId: Int = 0): DisplayInfo? {
        val info = global.javaClass.getMethod("getDisplayInfo", Int::class.javaPrimitiveType).invoke(global, displayId) ?: return current
        val cls = info.javaClass
        val fresh = DisplayInfo(
            cls.getDeclaredField("logicalWidth").getInt(info),
            cls.getDeclaredField("logicalHeight").getInt(info),
            cls.getDeclaredField("rotation").getInt(info),
            cls.getDeclaredField("layerStack").getInt(info),
        )
        current = fresh
        return fresh
    }

    /**
     * Calls [onChange] as soon as the display changes, instead of waiting for the next poll. The signature of
     * DisplayManagerGlobal.registerDisplayListener differs across Android versions, so every known shape is tried.
     * Returns false when none matched.
     */
    fun listen(displayId: Int, onChange: () -> Unit): Boolean {
        val thread = HandlerThread("display-listener").apply { isDaemon = true; start() }
        val handler = Handler(thread.looper)
        val listener = object : DisplayManager.DisplayListener {
            override fun onDisplayAdded(id: Int) {}
            override fun onDisplayRemoved(id: Int) {}
            override fun onDisplayChanged(id: Int) {
                if (id == displayId) onChange()
            }
        }
        val methods = global.javaClass.methods
            .filter { it.name == "registerDisplayListener" && it.parameterTypes.size >= 2 }
            .filter { it.parameterTypes[0] == DisplayManager.DisplayListener::class.java && it.parameterTypes[1] == Handler::class.java }
            .sortedByDescending { it.parameterTypes.size }
        for (method in methods) {
            val args: Array<Any?> = when (method.parameterTypes.size) {
                2 -> arrayOf(listener, handler)
                3 -> arrayOf(listener, handler, displayChangedFlag)
                4 -> arrayOf(listener, handler, displayChangedFlag, FakeContext.PACKAGE_NAME)
                else -> continue
            }
            try {
                method.invoke(global, *args)
                return true
            } catch (e: Exception) {
                Ln.d("registerDisplayListener with ${method.parameterTypes.size} arguments failed: $e")
            }
        }
        thread.quit()
        return false
    }

    /** Android 16 renumbered these flags, so the platform's own value is read where it exists. */
    private val displayChangedFlag: Long by lazy {
        val names = listOf("INTERNAL_EVENT_FLAG_DISPLAY_BASIC_CHANGED", "INTERNAL_EVENT_FLAG_DISPLAY_CHANGED", "EVENT_FLAG_DISPLAY_CHANGED")
        for (name in names) {
            try {
                return@lazy global.javaClass.getDeclaredField(name).apply { isAccessible = true }.getLong(null)
            } catch (e: Exception) {
                // try the next name
            }
        }
        1L shl 2
    }

    fun createVirtualDisplay(name: String, width: Int, height: Int, displayIdToMirror: Int, surface: Surface): VirtualDisplay {
        val int = Int::class.javaPrimitiveType
        val method = DisplayManager::class.java.getMethod(
            "createVirtualDisplay", String::class.java, int, int, int, Surface::class.java,
        )
        return method.invoke(null, name, width, height, displayIdToMirror, surface) as VirtualDisplay
    }
}

@SuppressLint("PrivateApi")
object SurfaceControlApi {
    private val cls: Class<*> = Class.forName("android.view.SurfaceControl")

    fun createDisplay(name: String, secure: Boolean): IBinder =
        cls.getMethod("createDisplay", String::class.java, Boolean::class.javaPrimitiveType).invoke(null, name, secure) as IBinder

    fun destroyDisplay(token: IBinder) {
        cls.getMethod("destroyDisplay", IBinder::class.java).invoke(null, token)
    }

    fun configure(token: IBinder, surface: Surface, layerStackRect: Rect, displayRect: Rect, layerStack: Int) {
        cls.getMethod("openTransaction").invoke(null)
        try {
            cls.getMethod("setDisplaySurface", IBinder::class.java, Surface::class.java).invoke(null, token, surface)
            cls.getMethod("setDisplayProjection", IBinder::class.java, Int::class.javaPrimitiveType, Rect::class.java, Rect::class.java)
                .invoke(null, token, 0, layerStackRect, displayRect)
            cls.getMethod("setDisplayLayerStack", IBinder::class.java, Int::class.javaPrimitiveType).invoke(null, token, layerStack)
        } finally {
            cls.getMethod("closeTransaction").invoke(null)
        }
    }
}

@SuppressLint("PrivateApi,DiscouragedPrivateApi")
object Input {
    private const val INJECT_MODE_ASYNC = 0
    private const val INJECT_MODE_WAIT_FOR_FINISH = 2

    private val manager: Any by lazy {
        val cls = try {
            Class.forName("android.hardware.input.InputManagerGlobal")
        } catch (e: ClassNotFoundException) {
            android.hardware.input.InputManager::class.java
        }
        cls.getDeclaredMethod("getInstance").invoke(null)!!
    }

    private val inject: Method by lazy {
        manager.javaClass.getMethod("injectInputEvent", InputEvent::class.java, Int::class.javaPrimitiveType)
    }

    /** With [wait], returns only once the focused app has handled the event. */
    fun inject(event: InputEvent, wait: Boolean = false): Boolean = try {
        inject.invoke(manager, event, if (wait) INJECT_MODE_WAIT_FOR_FINISH else INJECT_MODE_ASYNC) as Boolean
    } catch (e: ReflectiveOperationException) {
        Ln.e("Could not inject input event", e)
        false
    }
}

@SuppressLint("PrivateApi,DiscouragedPrivateApi")
object Power {
    private val manager: Any by lazy { Services.get("power", "android.os.IPowerManager") }

    fun isScreenOn(): Boolean = try {
        manager.javaClass.getMethod("isInteractive").invoke(manager) as Boolean
    } catch (e: ReflectiveOperationException) {
        Ln.e("Could not read the screen state", e)
        true
    }
}

@SuppressLint("PrivateApi,DiscouragedPrivateApi")
object Windows {
    private val manager: Any by lazy { Services.get("window", "android.view.IWindowManager") }
    private val int = Int::class.javaPrimitiveType

    fun rotation(): Int = try {
        val cls = manager.javaClass
        val method = try {
            cls.getMethod("getDefaultDisplayRotation")
        } catch (e: NoSuchMethodException) {
            cls.getMethod("getRotation")
        }
        method.invoke(manager) as Int
    } catch (e: ReflectiveOperationException) {
        Ln.e("Could not read the rotation", e)
        0
    }

    fun isRotationFrozen(displayId: Int): Boolean = try {
        val cls = manager.javaClass
        try {
            cls.getMethod("isDisplayRotationFrozen", int).invoke(manager, displayId) as Boolean
        } catch (e: NoSuchMethodException) {
            cls.getMethod("isRotationFrozen").invoke(manager) as Boolean
        }
    } catch (e: ReflectiveOperationException) {
        Ln.e("Could not read the rotation lock", e)
        false
    }

    fun freezeRotation(displayId: Int, rotation: Int) = callFirst(
        { it.getMethod("freezeDisplayRotation", int, int, String::class.java).invoke(manager, displayId, rotation, "another") },
        { it.getMethod("freezeDisplayRotation", int, int).invoke(manager, displayId, rotation) },
        { it.getMethod("freezeRotation", int).invoke(manager, rotation) },
    )

    fun thawRotation(displayId: Int) = callFirst(
        { it.getMethod("thawDisplayRotation", int, String::class.java).invoke(manager, displayId, "another") },
        { it.getMethod("thawDisplayRotation", int).invoke(manager, displayId) },
        { it.getMethod("thawRotation").invoke(manager) },
    )

    private fun callFirst(vararg variants: (Class<*>) -> Any?) {
        for (variant in variants) {
            try {
                variant(manager.javaClass)
                return
            } catch (e: NoSuchMethodException) {
                continue
            } catch (e: ReflectiveOperationException) {
                Ln.e("Could not change the rotation", e)
                return
            }
        }
    }
}

@SuppressLint("PrivateApi,DiscouragedPrivateApi")
object Activities {
    private val manager: Any by lazy {
        Class.forName("android.app.ActivityManagerNative").getDeclaredMethod("getDefault").invoke(null)!!
    }

    fun start(intent: Intent) {
        try {
            val method = manager.javaClass.getMethod(
                "startActivityAsUser",
                Class.forName("android.app.IApplicationThread"), String::class.java, Intent::class.java, String::class.java,
                IBinder::class.java, String::class.java, Int::class.javaPrimitiveType, Int::class.javaPrimitiveType,
                Class.forName("android.app.ProfilerInfo"), android.os.Bundle::class.java, Int::class.javaPrimitiveType,
            )
            method.invoke(manager, null, FakeContext.PACKAGE_NAME, intent, null, null, null, 0, 0, null, null, -2)
        } catch (e: Throwable) {
            Ln.e("Could not start activity", e)
        }
    }

    fun forceStop(packageName: String) {
        try {
            manager.javaClass.getMethod("forceStopPackage", String::class.java, Int::class.javaPrimitiveType)
                .invoke(manager, packageName, -2)
        } catch (e: Throwable) {
            Ln.e("Could not stop package", e)
        }
    }
}

/** The system clipboard. Typing goes through it for characters the virtual keyboard has no key for, such as ą or emoji. */
@SuppressLint("PrivateApi,DiscouragedPrivateApi")
object Clipboard {
    /** Marks clips that came from the computer, so they are never sent back to it. */
    private const val LABEL = "another"
    private const val LISTENER = "android.content.IOnPrimaryClipChangedListener"

    private val manager: Any by lazy { Services.get("clipboard", "android.content.IClipboard") }

    fun set(text: String): Boolean = try {
        call("setPrimaryClip", ClipData.newPlainText(LABEL, text))
        true
    } catch (e: Exception) {
        Ln.e("Could not set the clipboard", e)
        false
    }

    /** The text copied on the phone, or null when there is none or it came from the computer. */
    fun copiedText(): String? = try {
        (call("getPrimaryClip") as ClipData?)
            ?.takeIf { it.itemCount > 0 && it.description?.label?.toString() != LABEL }
            ?.getItemAt(0)?.text?.toString()?.takeIf { it.isNotEmpty() }
    } catch (e: Exception) {
        Ln.e("Could not read the clipboard", e)
        null
    }

    /** Calls [onChange] on a binder thread whenever the clipboard changes. */
    fun listen(onChange: () -> Unit) {
        try {
            val binder = object : Binder() {
                override fun onTransact(code: Int, data: Parcel, reply: Parcel?, flags: Int): Boolean {
                    if (code != FIRST_CALL_TRANSACTION) return super.onTransact(code, data, reply, flags)
                    onChange()
                    return true
                }
            }
            val type = Class.forName(LISTENER)
            val listener = Proxy.newProxyInstance(type.classLoader, arrayOf(type)) { _, method, _ ->
                if (method.name == "asBinder") binder else null
            }
            call("addPrimaryClipChangedListener", listener)
        } catch (e: Exception) {
            Ln.e("Could not follow the clipboard", e)
        }
    }

    /** Android versions add a user id, an attribution tag and a device id to these calls, so arguments go by type. */
    private fun call(name: String, value: Any? = null): Any? {
        val method = manager.javaClass.methods.first { it.name == name }
        var named = false
        val args = method.parameterTypes.map { type ->
            when {
                type == String::class.java -> if (named) null else FakeContext.PACKAGE_NAME.also { named = true }
                type == Int::class.javaPrimitiveType -> 0
                type == Boolean::class.javaPrimitiveType -> true
                else -> value
            }
        }
        return method.invoke(manager, *args.toTypedArray())
    }
}

object Platform {
    /** Since Android 12, shell cannot create secure displays. Android 12 previews still report SDK R with codename "S". */
    val canCreateSecureDisplay: Boolean
        get() = Build.VERSION.SDK_INT < Build.VERSION_CODES.R ||
            (Build.VERSION.SDK_INT == Build.VERSION_CODES.R && Build.VERSION.CODENAME != "S")
}
