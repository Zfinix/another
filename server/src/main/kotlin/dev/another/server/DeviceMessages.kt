package dev.another.server

import java.io.DataOutputStream
import java.io.IOException
import java.io.OutputStream

/** Sends messages from the phone back over the control channel. The layout matches scrcpy 2.7. */
class DeviceMessages(output: OutputStream) {

    companion object {
        private const val TYPE_CLIPBOARD = 0
        private const val MAX_TEXT_BYTES = 256 * 1024
    }

    private val output = DataOutputStream(output.buffered())

    @Synchronized
    fun sendClipboard(text: String) {
        val bytes = text.toByteArray(Charsets.UTF_8)
        if (bytes.size > MAX_TEXT_BYTES) {
            Ln.w("Not sending ${bytes.size} bytes of copied text")
            return
        }
        try {
            output.writeByte(TYPE_CLIPBOARD)
            output.writeInt(bytes.size)
            output.write(bytes)
            output.flush()
        } catch (e: IOException) {
            Ln.d("Could not send the clipboard: ${e.message}")
        }
    }
}
