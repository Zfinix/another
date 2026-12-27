//! Keeps the PS button for the console. macOS opens its Games overlay with it unless the app in
//! front asks for the button, so the helper in the background cannot do this for us.

use objc2::rc::Retained;
use objc2::runtime::{AnyObject, NSObject};
use objc2::{class, define_class, msg_send, sel, AnyThread};
use objc2_foundation::{NSArray, NSNotification, NSNotificationCenter, NSString};
use std::cell::OnceCell;

const SYSTEM_GESTURE_DISABLED: isize = 2;

#[link(name = "GameController", kind = "framework")]
extern "C" {
    static GCControllerDidConnectNotification: &'static NSString;
}

define_class!(
    #[unsafe(super(NSObject))]
    #[name = "AnotherControllerButtons"]
    struct Buttons;

    impl Buttons {
        #[unsafe(method(connected:))]
        fn connected(&self, note: &NSNotification) {
            if let Some(controller) = note.object() {
                unsafe { claim_buttons(&controller) };
            }
        }
    }
);

thread_local! {
    static WATCHING: OnceCell<Retained<Buttons>> = const { OnceCell::new() };
}

/// Claims the buttons of every controller, now and as they connect. Call it on the main thread.
pub fn claim() {
    WATCHING.with(|watching| {
        watching.get_or_init(|| {
            let buttons: Retained<Buttons> = unsafe { msg_send![Buttons::alloc(), init] };
            unsafe {
                NSNotificationCenter::defaultCenter().addObserver_selector_name_object(
                    &buttons,
                    sel!(connected:),
                    Some(GCControllerDidConnectNotification),
                    None,
                );
            }
            buttons
        });
    });
    let controllers: Retained<NSArray<AnyObject>> = unsafe { msg_send![class!(GCController), controllers] };
    for controller in controllers.iter() {
        unsafe { claim_buttons(&controller) };
    }
}

unsafe fn claim_buttons(controller: &AnyObject) {
    let pad: Option<Retained<AnyObject>> = msg_send![controller, extendedGamepad];
    let Some(pad) = pad else {
        return;
    };
    let home: Option<Retained<AnyObject>> = msg_send![&*pad, buttonHome];
    let options: Option<Retained<AnyObject>> = msg_send![&*pad, buttonOptions];
    for button in [home, options].into_iter().flatten() {
        let _: () = msg_send![&*button, setPreferredSystemGestureState: SYSTEM_GESTURE_DISABLED];
    }
}
