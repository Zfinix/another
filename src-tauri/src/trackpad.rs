//! Plays with the Mac's trackpad. A clear view over the game takes the fingers, and the pointer
//! stays hidden in its place until the trackpad is given back.

use crate::ps5;
use crate::touch_sticks::{Sticks, TouchSticks};
use objc2::rc::Retained;
use objc2::runtime::{AnyObject, NSObjectProtocol};
use objc2::{define_class, msg_send, MainThreadMarker, MainThreadOnly};
use objc2_app_kit::{
    NSAutoresizingMaskOptions, NSCursor, NSEvent, NSEventModifierFlags, NSScreen, NSTouch, NSTouchPhase,
    NSTouchTypeMask, NSView, NSWindowOrderingMode,
};
use objc2_core_foundation::CGPoint;
use objc2_foundation::NSRect;
use std::cell::RefCell;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::Mutex;
use std::time::Duration;
use tauri::WebviewWindow;

const STEP: Duration = Duration::from_millis(8);
/// The size of a DualSense touchpad, in its own units.
const PAD_WIDTH: f64 = 1919.0;
const PAD_HEIGHT: f64 = 1079.0;
const PAD_FINGERS: usize = 2;

struct Play {
    round: u64,
    label: String,
    sticks: TouchSticks,
    sent: Sticks,
    /// Fingers that landed while Option was held, which the console's touchpad gets instead.
    pad: [Option<usize>; PAD_FINGERS],
}

static PLAY: Mutex<Option<Play>> = Mutex::new(None);
static ROUNDS: AtomicU64 = AtomicU64::new(0);

thread_local! {
    static VIEW: RefCell<Option<Retained<TouchView>>> = const { RefCell::new(None) };
}

#[link(name = "CoreGraphics", kind = "framework")]
extern "C" {
    fn CGAssociateMouseAndMouseCursorPosition(connected: u32) -> i32;
    fn CGWarpMouseCursorPosition(to: CGPoint) -> i32;
}

define_class!(
    #[unsafe(super(NSView))]
    #[thread_kind = MainThreadOnly]
    #[name = "AnotherTouchView"]
    struct TouchView;

    unsafe impl NSObjectProtocol for TouchView {}

    impl TouchView {
        #[unsafe(method(touchesBeganWithEvent:))]
        fn touches_began(&self, event: &NSEvent) {
            self.follow(event, NSTouchPhase::Began);
        }

        #[unsafe(method(touchesMovedWithEvent:))]
        fn touches_moved(&self, event: &NSEvent) {
            self.follow(event, NSTouchPhase::Moved);
        }

        #[unsafe(method(touchesEndedWithEvent:))]
        fn touches_ended(&self, event: &NSEvent) {
            self.follow(event, NSTouchPhase::Ended);
        }

        #[unsafe(method(touchesCancelledWithEvent:))]
        fn touches_cancelled(&self, event: &NSEvent) {
            self.follow(event, NSTouchPhase::Cancelled);
        }

        #[unsafe(method(mouseDown:))]
        fn mouse_down(&self, _event: &NSEvent) {}

        #[unsafe(method(rightMouseDown:))]
        fn right_mouse_down(&self, _event: &NSEvent) {}

        #[unsafe(method(scrollWheel:))]
        fn scroll_wheel(&self, _event: &NSEvent) {}
    }
);

impl TouchView {
    fn over(webview: &NSView, mtm: MainThreadMarker) -> Option<Retained<Self>> {
        let parent = unsafe { webview.superview() }?;
        let frame: NSRect = webview.frame();
        let view: Retained<Self> = unsafe { msg_send![Self::alloc(mtm), initWithFrame: frame] };
        view.setAutoresizingMask(NSAutoresizingMaskOptions::ViewWidthSizable | NSAutoresizingMaskOptions::ViewHeightSizable);
        view.setAllowedTouchTypes(NSTouchTypeMask::Indirect);
        // A finger that holds still to keep walking would otherwise stop counting.
        view.setWantsRestingTouches(true);
        parent.addSubview_positioned_relativeTo(&view, NSWindowOrderingMode::Above, Some(webview));
        Some(view)
    }

    fn follow(&self, event: &NSEvent, phase: NSTouchPhase) {
        let Ok(mut play) = PLAY.lock() else {
            return;
        };
        let Some(play) = play.as_mut() else {
            return;
        };
        let for_pad = event.modifierFlags().contains(NSEventModifierFlags::Option);
        for touch in event.touchesMatchingPhase_inView(phase, Some(self)).iter() {
            play.follow(&touch, phase, for_pad);
        }
    }

    /// Where the middle of the view is, from the top left of the main screen.
    fn middle(&self, mtm: MainThreadMarker) -> Option<CGPoint> {
        let window = self.window()?;
        let place = window.convertRectToScreen(self.convertRect_toView(self.bounds(), None));
        let main = NSScreen::screens(mtm).firstObject()?.frame();
        Some(CGPoint::new(
            place.origin.x + place.size.width / 2.0,
            main.size.height - place.origin.y - place.size.height / 2.0,
        ))
    }
}

impl Play {
    fn follow(&mut self, touch: &NSTouch, phase: NSTouchPhase, for_pad: bool) {
        let identity: Retained<AnyObject> = unsafe { msg_send![touch, identity] };
        let id: usize = unsafe { msg_send![&*identity, hash] };
        let place = touch.normalizedPosition();
        let size = touch.deviceSize();
        let at = (place.x * size.width, place.y * size.height);
        let slot = self.pad.iter().position(|finger| *finger == Some(id));
        match phase {
            NSTouchPhase::Began if touch.isResting() => {}
            NSTouchPhase::Began if for_pad => {
                if let Some(slot) = self.pad.iter().position(Option::is_none) {
                    self.pad[slot] = Some(id);
                    self.touch_pad(slot, place);
                }
            }
            NSTouchPhase::Began => self.sticks.down(id, at, size.width),
            NSTouchPhase::Moved => match slot {
                Some(slot) => self.touch_pad(slot, place),
                None => self.sticks.slide(id, at),
            },
            _ => match slot {
                Some(slot) => self.leave_pad(slot),
                None => self.sticks.up(id),
            },
        }
    }

    fn touch_pad(&self, slot: usize, place: CGPoint) {
        let (x, y) = (place.x.clamp(0.0, 1.0) * PAD_WIDTH, (1.0 - place.y.clamp(0.0, 1.0)) * PAD_HEIGHT);
        ps5::send(&self.label, format!("touch {} {} {}", slot, x as u16, y as u16));
    }

    fn leave_pad(&mut self, slot: usize) {
        self.pad[slot] = None;
        ps5::send(&self.label, format!("touch {}", slot));
    }

    fn send_sticks(&mut self, sticks: Sticks) {
        if sticks == self.sent {
            return;
        }
        self.sent = sticks;
        let reach = |value: f64| (value.clamp(-1.0, 1.0) * f64::from(i16::MAX)) as i16;
        // The console's sticks count downwards.
        let ((lx, ly), (rx, ry)) = (sticks.left, sticks.right);
        ps5::send(&self.label, format!("sticks {} {} {} {}", reach(lx), reach(-ly), reach(rx), reach(-ry)));
    }
}

/// Gives the trackpad to the game in this window.
pub fn start(window: &WebviewWindow) -> tauri::Result<()> {
    let label = window.label().to_string();
    window.with_webview(move |webview| {
        let Some(mtm) = MainThreadMarker::new() else {
            return;
        };
        stop_any();
        let Some(view) = unsafe { (webview.inner() as *mut NSView).as_ref() }.and_then(|view| TouchView::over(view, mtm)) else {
            return;
        };
        let round = ROUNDS.fetch_add(1, Ordering::Relaxed);
        if let Ok(mut play) = PLAY.lock() {
            *play = Some(Play { round, label, sticks: TouchSticks::default(), sent: Sticks::default(), pad: [None; PAD_FINGERS] });
        }
        unsafe {
            if let Some(middle) = view.middle(mtm) {
                CGWarpMouseCursorPosition(middle);
            }
            CGAssociateMouseAndMouseCursorPosition(0);
        }
        NSCursor::hide();
        VIEW.with(|slot| *slot.borrow_mut() = Some(view));
        std::thread::spawn(move || keep_sending(round));
    })
}

/// Gives the trackpad back if this window's game has it. Call it on the main thread.
pub fn stop(label: &str) {
    if PLAY.lock().is_ok_and(|play| play.as_ref().is_some_and(|play| play.label == label)) {
        stop_any();
    }
}

fn stop_any() {
    let Some(view) = VIEW.with(|slot| slot.borrow_mut().take()) else {
        return;
    };
    view.removeFromSuperview();
    unsafe { CGAssociateMouseAndMouseCursorPosition(1) };
    NSCursor::unhide();
    if let Some(mut play) = PLAY.lock().ok().and_then(|mut play| play.take()) {
        play.send_sticks(Sticks::default());
        for slot in 0..PAD_FINGERS {
            play.leave_pad(slot);
        }
    }
}

/// The camera keeps turning between touches, so the sticks are worked out on a clock.
fn keep_sending(round: u64) {
    loop {
        std::thread::sleep(STEP);
        let Ok(mut play) = PLAY.lock() else {
            return;
        };
        let Some(play) = play.as_mut().filter(|play| play.round == round) else {
            return;
        };
        let sticks = play.sticks.step(STEP);
        play.send_sticks(sticks);
    }
}
