//! Shows a game stream's frames in step with the screen. A display link picks the frame for each
//! refresh, and Smooth motion can add a generated frame between every two real ones.

use crate::native_video::SendLayer;
use crate::pacing::{PaceStats, Pacer};
use anyhow::{anyhow, Result};
use objc2::rc::{autoreleasepool, Retained};
use objc2::runtime::{AnyClass, AnyObject, NSObject, ProtocolObject};
use objc2::{define_class, msg_send, sel, AnyThread, DefinedClass};
use objc2_core_foundation::{kCFRunLoopDefaultMode, CFDictionary, CFRetained, CFRunLoop};
use objc2_core_media::CMTime;
use objc2_core_video::{
    CVPixelBuffer, CVPixelBufferGetHeight, CVPixelBufferGetIOSurface, CVPixelBufferGetWidth, CVPixelBufferPool,
};
use objc2_foundation::{NSArray, NSNumber, NSQualityOfService, NSRunLoop, NSRunLoopCommonModes, NSThread};
use objc2_quartz_core::{CACurrentMediaTime, CADisplayLink, CAFrameRateRange, CATransaction};
use objc2_video_toolbox::{
    VTFrameProcessor, VTFrameProcessorFrame, VTLowLatencyFrameInterpolationConfiguration,
    VTLowLatencyFrameInterpolationParameters,
};
use std::collections::VecDeque;
use std::ptr::{self, NonNull};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::mpsc::{Receiver, SyncSender};
use std::sync::{Arc, Mutex, Weak};
use std::time::Duration;
use tauri::WebviewWindow;

const LINK_TIMEOUT: Duration = Duration::from_secs(2);
const RUN_LOOP_SLICE_S: f64 = 0.5;
const KEPT_FRAMES: usize = 2;
const SMOOTH_RATE: CAFrameRateRange = CAFrameRateRange { minimum: 60.0, maximum: 120.0, preferred: 120.0 };
/// Screens slower than this have no refresh to spare for a generated frame.
const SLOWEST_SMOOTH_REFRESH: f64 = 1.0 / 90.0;
/// Frames further apart than this have lost frames between them, which would smear when blended.
const MAX_SMOOTH_GAP: f64 = 0.025;
const MICROS: f64 = 1_000_000.0;

pub(crate) type Frame = CFRetained<CVPixelBuffer>;

struct Job {
    previous: (f64, Frame),
    current: (f64, Frame),
}

// CoreFoundation retain and release are thread-safe, and nobody writes to a decoded frame.
unsafe impl Send for Job {}

struct Inner {
    layer: Arc<SendLayer>,
    pacer: Mutex<Pacer<Frame>>,
    shown: Mutex<VecDeque<Frame>>,
    last: Mutex<Option<(f64, Frame)>>,
    smooth: Mutex<Option<SyncSender<Job>>>,
    /// Whether generated frames are coming out, so the schedule has to wait for them.
    generating: AtomicBool,
    refresh: AtomicU64,
    stopped: AtomicBool,
}

// The pixel buffers are only touched behind the mutexes above.
unsafe impl Send for Inner {}
unsafe impl Sync for Inner {}

pub struct Presenter(Arc<Inner>);

struct Ticker {
    link: Retained<CADisplayLink>,
}

unsafe impl Send for Ticker {}

define_class!(
    #[unsafe(super(NSObject))]
    #[name = "AnotherFramePacer"]
    #[ivars = Weak<Inner>]
    struct Target;

    impl Target {
        #[unsafe(method(tick:))]
        fn tick(&self, link: &CADisplayLink) {
            if let Some(inner) = self.ivars().upgrade() {
                autoreleasepool(|_| inner.tick(link));
            }
        }
    }
);

impl Presenter {
    /// Ties the layer to the refreshes of whichever screen the window is on. Needs macOS 14.
    pub fn start(window: &WebviewWindow, layer: Arc<SendLayer>) -> Result<Self> {
        let inner = Arc::new(Inner::new(layer));
        let (tx, rx) = std::sync::mpsc::channel();
        let weak = Arc::downgrade(&inner);
        window.with_webview(move |webview| {
            let _ = tx.send(unsafe { create_ticker(webview.inner() as *mut AnyObject, weak) });
        })?;
        let ticker = rx
            .recv_timeout(LINK_TIMEOUT)
            .map_err(|_| anyhow!("Timed out starting the display link"))?
            .ok_or_else(|| anyhow!("This macOS has no display link for windows"))?;
        let running = inner.clone();
        std::thread::Builder::new().name("frame-pacer".into()).spawn(move || run(ticker, &running))?;
        Ok(Self(inner))
    }

    pub fn show(&self, frame: &Frame, pts: u64) {
        self.0.show(frame, pts as f64 / MICROS);
    }

    pub fn has_picture(&self) -> bool {
        self.0.last.lock().is_ok_and(|last| last.is_some())
    }

    pub fn latest(&self) -> Option<Frame> {
        self.0.last.lock().ok()?.as_ref().map(|(_, frame)| frame.clone())
    }

    pub fn set_smooth(&self, on: bool) {
        let jobs = on.then(|| {
            let (tx, rx) = std::sync::mpsc::sync_channel(1);
            let inner = Arc::downgrade(&self.0);
            std::thread::spawn(move || generate(&rx, &inner));
            tx
        });
        if let Ok(mut smooth) = self.0.smooth.lock() {
            *smooth = jobs;
            self.0.generating.store(false, Ordering::Relaxed);
        }
        if let Ok(mut pacer) = self.0.pacer.lock() {
            pacer.refit();
        }
    }

    pub fn take_stats(&self) -> PaceStats {
        self.0.pacer.lock().map(|mut pacer| pacer.take_stats()).unwrap_or_default()
    }

    pub fn is_generating(&self) -> bool {
        self.0.generating.load(Ordering::Relaxed)
    }
}

impl Drop for Presenter {
    fn drop(&mut self) {
        self.0.stopped.store(true, Ordering::Relaxed);
        if let Ok(mut smooth) = self.0.smooth.lock() {
            *smooth = None;
        }
    }
}

unsafe fn create_ticker(view: *mut AnyObject, inner: Weak<Inner>) -> Option<Ticker> {
    let view = view.as_ref()?;
    let supported: bool = msg_send![view, respondsToSelector: sel!(displayLinkWithTarget:selector:)];
    if !supported {
        return None;
    }
    let target = Target::alloc().set_ivars(inner);
    let target: Retained<Target> = msg_send![super(target), init];
    let link: Option<Retained<CADisplayLink>> =
        msg_send![view, displayLinkWithTarget: &*target, selector: sel!(tick:)];
    let link = link?;
    link.setPreferredFrameRateRange(SMOOTH_RATE);
    Some(Ticker { link })
}

/// Runs the display link away from the main thread, so a busy interface never delays a frame.
fn run(ticker: Ticker, inner: &Inner) {
    NSThread::currentThread().setQualityOfService(NSQualityOfService::UserInteractive);
    unsafe { ticker.link.addToRunLoop_forMode(&NSRunLoop::currentRunLoop(), NSRunLoopCommonModes) };
    while !inner.stopped.load(Ordering::Relaxed) {
        CFRunLoop::run_in_mode(unsafe { kCFRunLoopDefaultMode }, RUN_LOOP_SLICE_S, false);
    }
    ticker.link.invalidate();
}

impl Inner {
    fn new(layer: Arc<SendLayer>) -> Self {
        Self {
            layer,
            pacer: Mutex::default(),
            shown: Mutex::default(),
            last: Mutex::default(),
            smooth: Mutex::default(),
            generating: AtomicBool::new(false),
            refresh: AtomicU64::new(0),
            stopped: AtomicBool::new(false),
        }
    }

    fn show(&self, frame: &Frame, pts: f64) {
        let now = CACurrentMediaTime();
        let previous = self.last.lock().ok().and_then(|mut last| last.replace((pts, frame.clone())));
        let generating = self.generating.load(Ordering::Relaxed);
        if let Ok(mut pacer) = self.pacer.lock() {
            pacer.arrived(pts, now);
            if !generating {
                pacer.observe(pts, now);
            }
            pacer.push(pts, now, frame.clone());
        }
        let refresh = f64::from_bits(self.refresh.load(Ordering::Relaxed));
        if refresh > SLOWEST_SMOOTH_REFRESH {
            self.generating.store(false, Ordering::Relaxed);
            return;
        }
        let Some(previous) = previous.filter(|(at, _)| pts > *at && pts - at < MAX_SMOOTH_GAP) else {
            return;
        };
        if let Ok(smooth) = self.smooth.lock() {
            if let Some(jobs) = smooth.as_ref() {
                let _ = jobs.try_send(Job { previous, current: (pts, frame.clone()) });
            }
        }
    }

    fn show_generated(&self, frame: Frame, pts: f64) {
        let now = CACurrentMediaTime();
        let Ok(smooth) = self.smooth.lock() else {
            return;
        };
        if smooth.is_none() {
            return;
        }
        let Ok(mut pacer) = self.pacer.lock() else {
            return;
        };
        let latest = self.last.lock().ok().and_then(|last| last.as_ref().map(|(at, _)| *at)).unwrap_or(pts);
        if latest - pts > 2.0 * MAX_SMOOTH_GAP {
            return;
        }
        if !self.generating.swap(true, Ordering::Relaxed) {
            pacer.refit();
        }
        pacer.observe(pts, now);
        pacer.push(pts, now, frame);
    }

    fn tick(&self, link: &CADisplayLink) {
        self.refresh.store(link.duration().to_bits(), Ordering::Relaxed);
        let Some(frame) = self.pacer.lock().ok().and_then(|mut pacer| pacer.pick(link.timestamp(), link.duration())) else {
            return;
        };
        let Some(surface) = CVPixelBufferGetIOSurface(Some(&frame)) else {
            return;
        };
        CATransaction::begin();
        CATransaction::setDisableActions(true);
        unsafe { self.layer.0.setContents(Some(&*(CFRetained::as_ptr(&surface).as_ptr() as *const AnyObject))) };
        CATransaction::commit();
        if let Ok(mut shown) = self.shown.lock() {
            shown.push_back(frame);
            while shown.len() > KEPT_FRAMES {
                shown.pop_front();
            }
        }
    }
}

/// Whether this Mac can generate in-between frames. Needs macOS 26 and Apple silicon.
pub fn can_smooth() -> bool {
    AnyClass::get(c"VTLowLatencyFrameInterpolationConfiguration").is_some()
        && unsafe { VTLowLatencyFrameInterpolationConfiguration::isSupported() }
}

struct Interpolator {
    size: (usize, usize),
    processor: Retained<VTFrameProcessor>,
    pool: CFRetained<CVPixelBufferPool>,
}

impl Interpolator {
    unsafe fn new(size: (usize, usize)) -> Result<Self> {
        let config = VTLowLatencyFrameInterpolationConfiguration::initWithFrameWidth_frameHeight_numberOfInterpolatedFrames(
            VTLowLatencyFrameInterpolationConfiguration::alloc(),
            size.0 as isize,
            size.1 as isize,
            1,
        )
        .ok_or_else(|| anyhow!("No motion model for {}x{}", size.0, size.1))?;
        let processor = VTFrameProcessor::new();
        processor
            .startSessionWithConfiguration_error(ProtocolObject::from_ref(&*config))
            .map_err(|e| anyhow!("{}", e.localizedDescription()))?;
        let attributes = config.destinationPixelBufferAttributes();
        let attributes = &*(Retained::as_ptr(&attributes) as *const CFDictionary);
        let mut pool: *mut CVPixelBufferPool = ptr::null_mut();
        CVPixelBufferPool::create(None, None, Some(attributes), NonNull::from(&mut pool));
        let pool = NonNull::new(pool).ok_or_else(|| anyhow!("No buffers for the generated frames"))?;
        Ok(Self { size, processor, pool: CFRetained::from_raw(pool) })
    }

    unsafe fn between(&self, job: &Job) -> Result<Frame> {
        let mut made: *mut CVPixelBuffer = ptr::null_mut();
        CVPixelBufferPool::create_pixel_buffer(None, &self.pool, NonNull::from(&mut made));
        let made = CFRetained::from_raw(NonNull::new(made).ok_or_else(|| anyhow!("No buffer for a generated frame"))?);
        job.current.1.propagate_attachments(&made);
        let wrap = |frame: &Frame, pts: f64| {
            let time = CMTime::new((pts * MICROS) as i64, MICROS as i32);
            VTFrameProcessorFrame::initWithBuffer_presentationTimeStamp(VTFrameProcessorFrame::alloc(), frame, time)
                .ok_or_else(|| anyhow!("The frame has no surface"))
        };
        let parameters = VTLowLatencyFrameInterpolationParameters::initWithSourceFrame_previousFrame_interpolationPhase_destinationFrames(
            VTLowLatencyFrameInterpolationParameters::alloc(),
            &*wrap(&job.current.1, job.current.0)?,
            &*wrap(&job.previous.1, job.previous.0)?,
            &NSArray::from_retained_slice(&[NSNumber::new_f32(0.5)]),
            &NSArray::from_retained_slice(&[wrap(&made, middle(job))?]),
        )
        .ok_or_else(|| anyhow!("The frames do not fit the motion model"))?;
        self.processor
            .processWithParameters_error(ProtocolObject::from_ref(&*parameters))
            .map_err(|e| anyhow!("{}", e.localizedDescription()))?;
        Ok(made)
    }
}

impl Drop for Interpolator {
    fn drop(&mut self) {
        unsafe { self.processor.endSession() };
    }
}

fn middle(job: &Job) -> f64 {
    (job.previous.0 + job.current.0) / 2.0
}

fn generate(jobs: &Receiver<Job>, inner: &Weak<Inner>) {
    NSThread::currentThread().setQualityOfService(NSQualityOfService::UserInteractive);
    let mut interpolator: Option<Interpolator> = None;
    while let Ok(job) = jobs.recv() {
        let made = autoreleasepool(|_| unsafe {
            let size = (CVPixelBufferGetWidth(&job.current.1), CVPixelBufferGetHeight(&job.current.1));
            if interpolator.as_ref().map_or(true, |i| i.size != size) {
                interpolator = Some(Interpolator::new(size)?);
            }
            interpolator.as_ref().map(|i| i.between(&job)).transpose()
        });
        let Some(inner) = inner.upgrade() else {
            return;
        };
        match made {
            Ok(Some(frame)) => inner.show_generated(frame, middle(&job)),
            Ok(None) => {}
            Err(e) => {
                eprintln!("[smooth-motion] {}", e);
                inner.generating.store(false, Ordering::Relaxed);
                return;
            }
        }
    }
}
