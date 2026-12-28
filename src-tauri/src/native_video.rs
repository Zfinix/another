//! Native video path for macOS: VideoToolbox decodes into IOSurfaces that become the contents of a
//! CALayer placed behind the transparent mirror canvas. Frames never pass through the webview, so
//! there is no WebSocket, no WebCodecs and no canvas draw between the decoder and the screen.

use crate::paced_video::{self, Presenter};
use crate::video::{FrameEvent, VideoCodec};
use anyhow::{anyhow, Result};
use objc2::rc::{autoreleasepool, Retained};
use objc2::runtime::AnyObject;
use objc2::msg_send;
use objc2_core_foundation::{CFBoolean, CGAffineTransform, CFDictionary, CFNumber, CFRetained, CFString, CFType, CGPoint, CGRect, CGSize};
use objc2_core_graphics::{kCGColorSpaceSRGB, CGColorSpace};
use objc2_core_image::{kCIContextPriorityRequestLow, CIContext, CIImage};
use objc2_core_media::{
    kCMBlockBufferAssureMemoryNowFlag, CMBlockBuffer, CMFormatDescription, CMSampleBuffer, CMTime,
    CMVideoFormatDescriptionCreateFromH264ParameterSets, CMVideoFormatDescriptionCreateFromHEVCParameterSets,
};
use objc2_core_video::{
    kCVPixelBufferIOSurfacePropertiesKey, kCVPixelBufferPixelFormatTypeKey, kCVPixelFormatType_32BGRA,
    kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, CVImageBuffer,
    CVPixelBuffer, CVPixelBufferGetBaseAddress, CVPixelBufferGetBaseAddressOfPlane,
    CVPixelBufferGetBytesPerRow, CVPixelBufferGetBytesPerRowOfPlane, CVPixelBufferGetHeight,
    CVPixelBufferGetIOSurface, CVPixelBufferGetWidth, CVPixelBufferLockBaseAddress, CVPixelBufferLockFlags,
    CVPixelBufferUnlockBaseAddress,
};
use objc2_foundation::{NSDictionary, NSNumber, NSString};
use objc2_quartz_core::{kCAGravityResizeAspect, CALayer, CATransaction};
use objc2_video_toolbox::{
    kVTDecompressionPropertyKey_RealTime, VTDecodeFrameFlags, VTDecodeInfoFlags,
    VTDecompressionOutputCallbackRecord, VTDecompressionSession, VTSession, VTSessionSetProperty,
};
use std::collections::{HashMap, VecDeque};
use std::ffi::c_void;
use std::ptr::{self, NonNull};
use std::sync::mpsc::{Receiver, Sender};
use std::sync::{Arc, LazyLock, Mutex, Weak};
use std::time::{Duration, Instant};
use tauri::ipc::Channel;
use tauri::WebviewWindow;

const STATS_INTERVAL: Duration = Duration::from_secs(1);
const KEPT_PIXEL_BUFFERS: usize = 2;
const NAL_LENGTH_SIZE: i32 = 4;
const ATTACH_TIMEOUT: Duration = Duration::from_secs(2);
const PROBE_REGION: usize = 16;
const PROBE_THRESHOLD: f64 = 25.0;
const BYTES_PER_PIXEL: usize = 4;
const PICTURE_WIDTH: f64 = 1280.0;
const DARK_LUMA: u64 = 22;
const LUMA_STEP: usize = 40;

pub(crate) struct SendLayer(pub(crate) Retained<CALayer>);
unsafe impl Send for SendLayer {}
unsafe impl Sync for SendLayer {}

struct Placement {
    layer: Arc<SendLayer>,
    window: WebviewWindow,
}

/// Matches the rounded video frame in the mirror window.
const VIDEO_CORNER_RADIUS: f64 = 12.0;

/// Each mirror window has its own layer, frame and decoder, keyed by the window label.
static PLACEMENTS: LazyLock<Mutex<HashMap<String, Placement>>> = LazyLock::new(Default::default);
/// x, y, width and height of the video in the window, in points, and whether its corners are rounded.
type FrameRect = (f64, f64, f64, f64, bool);
static FRAMES: LazyLock<Mutex<HashMap<String, FrameRect>>> = LazyLock::new(Default::default);
static ACTIVE: LazyLock<Mutex<HashMap<String, Weak<DecodeContext>>>> = LazyLock::new(Default::default);

struct Probe {
    x: f64,
    y: f64,
    baseline: Vec<u8>,
    seen: Sender<Instant>,
}

#[derive(Default)]
struct Stats {
    frames: u32,
    bytes: usize,
    decode_ms_total: f64,
    lag_ms_total: f64,
    lag_ms_max: f64,
    lag_ms_min: Option<f64>,
    screen_ms_total: f64,
    screen_ms_max: f64,
    screen_samples: u32,
    arrive_ms_total: f64,
    arrive_samples: u32,
    packets: u32,
    lag_baseline: Option<(f64, u64)>,
    last_emit: Option<Instant>,
}

struct FrameContext {
    started: Instant,
    pts: u64,
    capture_ms: Option<f64>,
}

fn epoch_ms() -> f64 {
    std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_secs_f64() * 1000.0)
        .unwrap_or(0.0)
}

struct DecodeContext {
    label: String,
    layer: Arc<SendLayer>,
    channel: Channel<FrameEvent>,
    stats: Mutex<Stats>,
    shown: Mutex<VecDeque<CFRetained<CVPixelBuffer>>>,
    size: Mutex<(usize, usize)>,
    probe: Mutex<Option<Probe>>,
    presenter: Option<Presenter>,
}

// The pixel buffers are only touched behind the mutexes above, and CoreFoundation retain and
// release are thread-safe, so the context can be shared with VideoToolbox's callback thread.
unsafe impl Send for DecodeContext {}
unsafe impl Sync for DecodeContext {}

pub struct NativeVideo {
    window: WebviewWindow,
    context: Arc<DecodeContext>,
    session: Option<CFRetained<VTDecompressionSession>>,
    format: Option<CFRetained<CMFormatDescription>>,
}

unsafe impl Send for NativeVideo {}

impl NativeVideo {
    /// `paced` shows frames evenly, in step with the screen, instead of the moment they decode.
    pub fn attach(window: WebviewWindow, channel: Channel<FrameEvent>, paced: bool) -> Result<Self> {
        let (tx, rx) = std::sync::mpsc::channel();
        window
            .with_webview(move |webview| {
                let view = webview.inner() as *mut AnyObject;
                let result = unsafe { attach_layer(view) }.map(SendLayer);
                let _ = tx.send(result);
            })
            .map_err(|e| anyhow!("No webview to attach the video layer to: {}", e))?;
        let layer = rx
            .recv_timeout(ATTACH_TIMEOUT)
            .map_err(|_| anyhow!("Timed out attaching the video layer"))?
            .ok_or_else(|| anyhow!("The webview has no layer to attach the video to"))?;
        let layer = Arc::new(layer);
        let label = window.label().to_string();

        if let Ok(mut placements) = PLACEMENTS.lock() {
            placements.insert(
                label.clone(),
                Placement {
                    layer: layer.clone(),
                    window: window.clone(),
                },
            );
        }
        reposition(&label);

        let presenter = if paced {
            Presenter::start(&window, layer.clone())
                .map_err(|e| eprintln!("[native-video] no frame pacing: {}", e))
                .ok()
        } else {
            None
        };
        let context = Arc::new(DecodeContext {
            label: label.clone(),
            layer,
            channel,
            stats: Mutex::new(Stats::default()),
            shown: Mutex::new(VecDeque::with_capacity(KEPT_PIXEL_BUFFERS + 1)),
            size: Mutex::new((0, 0)),
            probe: Mutex::new(None),
            presenter,
        });
        if let Ok(mut active) = ACTIVE.lock() {
            active.insert(label, Arc::downgrade(&context));
        }

        Ok(Self {
            window,
            context,
            session: None,
            format: None,
        })
    }

    pub fn configure(&mut self, codec: VideoCodec, parameter_sets: &[&[u8]]) -> Result<()> {
        self.invalidate();
        let format = unsafe { create_format(codec, parameter_sets)? };
        let session = unsafe { create_session(&format, &self.context)? };
        self.format = Some(format);
        self.session = Some(session);
        Ok(())
    }

    pub fn decode(&mut self, avcc: &[u8], pts: u64, recv_ms: f64, capture_ms: Option<f64>) -> Result<()> {
        let (Some(session), Some(format)) = (&self.session, &self.format) else {
            return Ok(());
        };
        self.record_packet(avcc.len(), pts, recv_ms, capture_ms);
        let sample = unsafe { create_sample(avcc, format)? };
        let started = Box::into_raw(Box::new(FrameContext {
            started: Instant::now(),
            pts,
            capture_ms,
        }));
        let mut info = VTDecodeInfoFlags::empty();
        let status = unsafe { session.decode_frame(&sample, VTDecodeFrameFlags::empty(), started.cast(), &mut info) };
        if status != 0 {
            drop(unsafe { Box::from_raw(started) });
            return Err(anyhow!("VideoToolbox could not decode a frame ({})", status));
        }
        Ok(())
    }

    pub fn pictures(&self) -> Pictures {
        Pictures(Arc::downgrade(&self.context))
    }

    /// Whether any picture has been decoded and put on screen.
    pub fn has_picture(&self) -> bool {
        match &self.context.presenter {
            Some(presenter) => presenter.has_picture(),
            None => self.context.shown.lock().is_ok_and(|shown| !shown.is_empty()),
        }
    }

    fn record_packet(&self, bytes: usize, pts: u64, recv_ms: f64, capture_ms: Option<f64>) {
        let Ok(mut stats) = self.context.stats.lock() else {
            return;
        };
        if let Some(capture_ms) = capture_ms {
            stats.arrive_ms_total += recv_ms - capture_ms;
            stats.arrive_samples += 1;
        }
        stats.bytes += bytes;
        stats.packets += 1;
        let offset = recv_ms - pts as f64 / 1000.0;
        let lag = match stats.lag_baseline {
            Some((base, last_pts)) if pts >= last_pts && offset >= base => {
                stats.lag_baseline = Some((base, pts));
                offset - base
            }
            _ => {
                stats.lag_baseline = Some((offset, pts));
                0.0
            }
        };
        stats.lag_ms_total += lag;
        stats.lag_ms_max = stats.lag_ms_max.max(lag);
        stats.lag_ms_min = Some(stats.lag_ms_min.map_or(lag, |min| min.min(lag)));
    }

    fn invalidate(&mut self) {
        if let Some(session) = self.session.take() {
            unsafe { session.invalidate() };
        }
        self.format = None;
    }
}

impl Drop for NativeVideo {
    fn drop(&mut self) {
        self.invalidate();
        let label = self.window.label();
        if let Ok(mut placements) = PLACEMENTS.lock() {
            if placements
                .get(label)
                .is_some_and(|p| Arc::ptr_eq(&p.layer, &self.context.layer))
            {
                placements.remove(label);
            }
        }
        if let Ok(mut active) = ACTIVE.lock() {
            if active.get(label).is_some_and(|context| context.upgrade().is_none()) {
                active.remove(label);
            }
        }
        let layer = self.context.layer.clone();
        let _ = self.window.with_webview(move |_| {
            layer.0.removeFromSuperlayer();
        });
    }
}

/// Takes the video layer off the webview right away, so the last frame never lingers behind the
/// translucent window once mirroring stops. Dropping the decoder later is then a no-op.
pub fn detach(label: &str) {
    let Some(placement) = PLACEMENTS.lock().ok().and_then(|mut p| p.remove(label)) else {
        return;
    };
    let layer = placement.layer.clone();
    let _ = placement.window.with_webview(move |_| {
        layer.0.removeFromSuperlayer();
    });
}

/// Watches decoded frames for a change around (x, y), given as fractions of the frame size. The
/// receiver gets the moment the first changed frame was put on the layer.
pub fn arm_probe(label: &str, x: f64, y: f64) -> Result<Receiver<Instant>> {
    let context = active_context(label)
        .ok_or_else(|| anyhow!("Native video is not running"))?;
    let latest = context
        .shown
        .lock()
        .ok()
        .and_then(|shown| shown.back().cloned())
        .ok_or_else(|| anyhow!("No frame on screen yet"))?;
    let baseline = unsafe { sample_region(&latest, x, y) }.ok_or_else(|| anyhow!("Could not read the frame"))?;
    let (seen, receiver) = std::sync::mpsc::channel();
    if let Ok(mut probe) = context.probe.lock() {
        *probe = Some(Probe { x, y, baseline, seen });
    }
    Ok(receiver)
}

/// Saves small pictures of a game stream from the frames already decoded for the screen.
pub struct Pictures(Weak<DecodeContext>);

impl Pictures {
    pub fn ended(&self) -> bool {
        self.0.strong_count() == 0
    }

    /// The picture on screen as a JPEG, or None before there is one and while the screen is black.
    pub fn take(&self) -> Option<Vec<u8>> {
        let frame = self.0.upgrade()?.presenter.as_ref()?.latest()?;
        picture(&frame)
    }
}

struct PictureMaker(Retained<CIContext>);

// Core Image contexts never change, so any thread can draw with one.
unsafe impl Send for PictureMaker {}
unsafe impl Sync for PictureMaker {}

/// Draws after everything else that wants the graphics chip.
static PICTURE_MAKER: LazyLock<PictureMaker> = LazyLock::new(|| unsafe {
    let low: &AnyObject = &NSNumber::new_bool(true);
    PictureMaker(CIContext::contextWithOptions(Some(&NSDictionary::from_slices(&[kCIContextPriorityRequestLow], &[low]))))
});

fn picture(frame: &CVPixelBuffer) -> Option<Vec<u8>> {
    autoreleasepool(|_| unsafe {
        if mean_luma(frame)? < DARK_LUMA {
            return None;
        }
        let scale = PICTURE_WIDTH / CVPixelBufferGetWidth(frame) as f64;
        let image = CIImage::imageWithCVPixelBuffer(frame)
            .imageByApplyingTransform_highQualityDownsample(CGAffineTransform { a: scale, b: 0.0, c: 0.0, d: scale, tx: 0.0, ty: 0.0 }, true);
        let colors = CGColorSpace::with_name(Some(kCGColorSpaceSRGB))?;
        let jpeg = PICTURE_MAKER.0.JPEGRepresentationOfImage_colorSpace_options(&image, &colors, &NSDictionary::new())?;
        Some(jpeg.to_vec())
    })
}

/// How bright the frame is, from a few of its pixels. Black is 16.
unsafe fn mean_luma(frame: &CVPixelBuffer) -> Option<u64> {
    if CVPixelBufferLockBaseAddress(frame, CVPixelBufferLockFlags::ReadOnly) != 0 {
        return None;
    }
    let base = CVPixelBufferGetBaseAddressOfPlane(frame, 0) as *const u8;
    let stride = CVPixelBufferGetBytesPerRowOfPlane(frame, 0);
    let mut sum = 0;
    let mut count = 0;
    if !base.is_null() {
        for y in (0..CVPixelBufferGetHeight(frame)).step_by(LUMA_STEP) {
            for x in (0..CVPixelBufferGetWidth(frame)).step_by(LUMA_STEP) {
                sum += u64::from(*base.add(y * stride + x));
                count += 1;
            }
        }
    }
    CVPixelBufferUnlockBaseAddress(frame, CVPixelBufferLockFlags::ReadOnly);
    (count > 0).then(|| sum / count)
}

fn active_context(label: &str) -> Option<Arc<DecodeContext>> {
    ACTIVE.lock().ok().and_then(|active| active.get(label).and_then(Weak::upgrade))
}

/// Adds a generated frame between every two real ones in a paced window.
pub fn set_smooth(label: &str, on: bool) {
    if let Some(presenter) = active_context(label).as_ref().and_then(|context| context.presenter.as_ref()) {
        presenter.set_smooth(on);
    }
}

pub fn can_smooth() -> bool {
    paced_video::can_smooth()
}

pub fn disarm_probe(label: &str) {
    if let Some(context) = active_context(label) {
        if let Ok(mut probe) = context.probe.lock() {
            *probe = None;
        }
    }
}

unsafe fn sample_region(pixel_buffer: &CVPixelBuffer, x: f64, y: f64) -> Option<Vec<u8>> {
    if CVPixelBufferLockBaseAddress(pixel_buffer, CVPixelBufferLockFlags::ReadOnly) != 0 {
        return None;
    }
    let base = CVPixelBufferGetBaseAddress(pixel_buffer) as *const u8;
    let stride = CVPixelBufferGetBytesPerRow(pixel_buffer);
    let width = CVPixelBufferGetWidth(pixel_buffer);
    let height = CVPixelBufferGetHeight(pixel_buffer);
    let region = if base.is_null() || width < PROBE_REGION || height < PROBE_REGION {
        None
    } else {
        let left = ((x * width as f64) as usize).saturating_sub(PROBE_REGION / 2).min(width - PROBE_REGION);
        let top = ((y * height as f64) as usize).saturating_sub(PROBE_REGION / 2).min(height - PROBE_REGION);
        let mut out = Vec::with_capacity(PROBE_REGION * PROBE_REGION * BYTES_PER_PIXEL);
        for row in top..top + PROBE_REGION {
            let start = base.add(row * stride + left * BYTES_PER_PIXEL);
            out.extend_from_slice(std::slice::from_raw_parts(start, PROBE_REGION * BYTES_PER_PIXEL));
        }
        Some(out)
    };
    CVPixelBufferUnlockBaseAddress(pixel_buffer, CVPixelBufferLockFlags::ReadOnly);
    region
}

fn mean_difference(a: &[u8], b: &[u8]) -> f64 {
    let total: u64 = a
        .chunks_exact(BYTES_PER_PIXEL)
        .zip(b.chunks_exact(BYTES_PER_PIXEL))
        .map(|(p, q)| (0..3).map(|i| u64::from(p[i].abs_diff(q[i]))).sum::<u64>())
        .sum();
    total as f64 / (a.len() / BYTES_PER_PIXEL).max(1) as f64 / 3.0
}

pub fn set_frame(label: &str, x: f64, y: f64, width: f64, height: f64, rounded: bool) {
    if let Ok(mut frames) = FRAMES.lock() {
        frames.insert(label.to_string(), (x, y, width, height, rounded));
    }
    reposition(label);
}

/// Forgets a closed window's frame so a new window with the same label starts clean.
pub fn forget(label: &str) {
    detach(label);
    if let Ok(mut frames) = FRAMES.lock() {
        frames.remove(label);
    }
}

fn reposition(label: &str) {
    let Some(frame) = FRAMES.lock().ok().and_then(|f| f.get(label).copied()) else {
        return;
    };
    let Some((layer, window)) = PLACEMENTS
        .lock()
        .ok()
        .and_then(|p| p.get(label).map(|p| (p.layer.clone(), p.window.clone())))
    else {
        return;
    };
    let _ = window.with_webview(move |webview| unsafe {
        let view = webview.inner() as *mut AnyObject;
        let Some(view) = view.as_ref() else {
            return;
        };
        let bounds: CGRect = msg_send![view, bounds];
        let flipped: bool = msg_send![view, isFlipped];
        let (x, top, width, height, rounded) = frame;
        let y = if flipped { top } else { bounds.size.height - top - height };
        CATransaction::begin();
        CATransaction::setDisableActions(true);
        layer.0.setFrame(CGRect::new(CGPoint::new(x, y), CGSize::new(width, height)));
        layer.0.setCornerRadius(if rounded { VIDEO_CORNER_RADIUS } else { 0.0 });
        CATransaction::commit();
    });
}

unsafe fn attach_layer(view: *mut AnyObject) -> Option<Retained<CALayer>> {
    let view = view.as_ref()?;
    let host: Option<Retained<CALayer>> = msg_send![view, layer];
    let host = host?;
    let layer = CALayer::new();
    layer.setContentsGravity(kCAGravityResizeAspect);
    layer.setOpaque(true);
    layer.setCornerRadius(VIDEO_CORNER_RADIUS);
    layer.setMasksToBounds(true);
    host.insertSublayer_atIndex(&layer, 0);
    set_draws_background(view as *const AnyObject as *mut AnyObject, false);
    Some(layer)
}

unsafe fn set_draws_background(view: *mut AnyObject, draws: bool) {
    let Some(view) = view.as_ref() else {
        return;
    };
    let value = NSNumber::new_bool(draws);
    let key = NSString::from_str("drawsBackground");
    let _: () = msg_send![view, setValue: &*value, forKey: &*key];
}

unsafe fn create_format(codec: VideoCodec, parameter_sets: &[&[u8]]) -> Result<CFRetained<CMFormatDescription>> {
    if parameter_sets.is_empty() {
        return Err(anyhow!("No parameter sets in the config packet"));
    }
    let mut pointers: Vec<NonNull<u8>> = parameter_sets
        .iter()
        .map(|set| NonNull::new(set.as_ptr() as *mut u8).ok_or_else(|| anyhow!("Empty parameter set")))
        .collect::<Result<_>>()?;
    let mut sizes: Vec<usize> = parameter_sets.iter().map(|set| set.len()).collect();
    let mut format: *const CMFormatDescription = ptr::null();
    let status = match codec {
        VideoCodec::H264 => CMVideoFormatDescriptionCreateFromH264ParameterSets(
            None,
            pointers.len(),
            NonNull::new_unchecked(pointers.as_mut_ptr()),
            NonNull::new_unchecked(sizes.as_mut_ptr()),
            NAL_LENGTH_SIZE,
            NonNull::from(&mut format),
        ),
        VideoCodec::H265 => CMVideoFormatDescriptionCreateFromHEVCParameterSets(
            None,
            pointers.len(),
            NonNull::new_unchecked(pointers.as_mut_ptr()),
            NonNull::new_unchecked(sizes.as_mut_ptr()),
            NAL_LENGTH_SIZE,
            None,
            NonNull::from(&mut format),
        ),
    };
    let format = NonNull::new(format as *mut CMFormatDescription)
        .filter(|_| status == 0)
        .ok_or_else(|| anyhow!("CoreMedia rejected the parameter sets ({})", status))?;
    Ok(CFRetained::from_raw(format))
}

unsafe fn create_session(
    format: &CMFormatDescription,
    context: &Arc<DecodeContext>,
) -> Result<CFRetained<VTDecompressionSession>> {
    let pixel_format = match context.presenter {
        Some(_) => kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
        None => kCVPixelFormatType_32BGRA,
    };
    let pixel_format = CFNumber::new_i32(pixel_format as i32);
    let surface_properties: CFRetained<CFDictionary<CFString, CFType>> = CFDictionary::from_slices(&[], &[]);
    let attributes: CFRetained<CFDictionary<CFString, CFType>> = CFDictionary::from_slices(
        &[kCVPixelBufferPixelFormatTypeKey, kCVPixelBufferIOSurfacePropertiesKey],
        &[pixel_format.as_ref(), surface_properties.as_ref()],
    );
    let callback = VTDecompressionOutputCallbackRecord {
        decompressionOutputCallback: Some(on_decoded),
        decompressionOutputRefCon: Arc::as_ptr(context) as *mut c_void,
    };
    let mut session: *mut VTDecompressionSession = ptr::null_mut();
    let status = VTDecompressionSession::create(
        None,
        format,
        None,
        Some(attributes.as_opaque()),
        &callback,
        NonNull::from(&mut session),
    );
    let session = NonNull::new(session)
        .filter(|_| status == 0)
        .ok_or_else(|| anyhow!("VideoToolbox could not create a decoder ({})", status))?;
    let session = CFRetained::from_raw(session);
    let as_session = &*(CFRetained::as_ptr(&session).as_ptr() as *const VTSession);
    VTSessionSetProperty(as_session, kVTDecompressionPropertyKey_RealTime, Some(CFBoolean::new(true).as_ref()));
    Ok(session)
}

unsafe fn create_sample(avcc: &[u8], format: &CMFormatDescription) -> Result<CFRetained<CMSampleBuffer>> {
    let mut block: *mut CMBlockBuffer = ptr::null_mut();
    let status = CMBlockBuffer::create_with_memory_block(
        None,
        ptr::null_mut(),
        avcc.len(),
        None,
        ptr::null(),
        0,
        avcc.len(),
        kCMBlockBufferAssureMemoryNowFlag,
        NonNull::from(&mut block),
    );
    let block = NonNull::new(block)
        .filter(|_| status == 0)
        .ok_or_else(|| anyhow!("CoreMedia could not allocate a block buffer ({})", status))?;
    let block = CFRetained::from_raw(block);
    let data = NonNull::new(avcc.as_ptr() as *mut c_void).ok_or_else(|| anyhow!("Empty packet"))?;
    let status = CMBlockBuffer::replace_data_bytes(data, &block, 0, avcc.len());
    if status != 0 {
        return Err(anyhow!("CoreMedia could not fill a block buffer ({})", status));
    }

    let mut sample: *mut CMSampleBuffer = ptr::null_mut();
    let size = avcc.len();
    let status = CMSampleBuffer::create_ready(
        None,
        Some(&block),
        Some(format),
        1,
        0,
        ptr::null(),
        1,
        &size,
        NonNull::from(&mut sample),
    );
    let sample = NonNull::new(sample)
        .filter(|_| status == 0)
        .ok_or_else(|| anyhow!("CoreMedia could not wrap a sample ({})", status))?;
    Ok(CFRetained::from_raw(sample))
}

unsafe extern "C-unwind" fn on_decoded(
    context: *mut c_void,
    frame_context: *mut c_void,
    status: i32,
    _flags: VTDecodeInfoFlags,
    image: *mut CVImageBuffer,
    _pts: CMTime,
    _duration: CMTime,
) {
    let frame = (!frame_context.is_null()).then(|| *Box::from_raw(frame_context as *mut FrameContext));
    let Some(context) = (context as *const DecodeContext).as_ref() else {
        return;
    };
    if status != 0 && context.presenter.is_some() {
        crate::ps5::refresh(&context.label);
    }
    let Some(image) = NonNull::new(image).filter(|_| status == 0) else {
        return;
    };
    let pixel_buffer: CFRetained<CVPixelBuffer> = CFRetained::retain(image.cast());
    if let Some(presenter) = &context.presenter {
        presenter.show(&pixel_buffer, frame.as_ref().map_or(0, |f| f.pts));
        context.record_size(&pixel_buffer);
        context.record_frame(frame, epoch_ms());
        return;
    }
    let Some(surface) = CVPixelBufferGetIOSurface(Some(&pixel_buffer)) else {
        return;
    };

    CATransaction::begin();
    CATransaction::setDisableActions(true);
    context
        .layer
        .0
        .setContents(Some(&*(CFRetained::as_ptr(&surface).as_ptr() as *const AnyObject)));
    CATransaction::commit();
    let shown_epoch_ms = epoch_ms();

    let shown_at = Instant::now();
    if let Ok(mut probe) = context.probe.lock() {
        let changed = probe.as_ref().is_some_and(|p| {
            sample_region(&pixel_buffer, p.x, p.y)
                .is_some_and(|now| mean_difference(&p.baseline, &now) > PROBE_THRESHOLD)
        });
        if changed {
            if let Some(p) = probe.take() {
                let _ = p.seen.send(shown_at);
            }
        }
    }

    context.record_size(&pixel_buffer);
    if let Ok(mut shown) = context.shown.lock() {
        shown.push_back(pixel_buffer);
        while shown.len() > KEPT_PIXEL_BUFFERS {
            shown.pop_front();
        }
    }
    context.record_frame(frame, shown_epoch_ms);
}

impl DecodeContext {
    fn record_size(&self, pixel_buffer: &CVPixelBuffer) {
        let width = CVPixelBufferGetWidth(pixel_buffer);
        let height = CVPixelBufferGetHeight(pixel_buffer);
        if let Ok(mut size) = self.size.lock() {
            if *size != (width, height) {
                *size = (width, height);
                let _ = self.channel.send(FrameEvent::NativeSize {
                    width: width as u32,
                    height: height as u32,
                });
            }
        }
    }

    fn record_frame(&self, frame: Option<FrameContext>, shown_epoch_ms: f64) {
        let Ok(mut stats) = self.stats.lock() else {
            return;
        };
        stats.frames += 1;
        if let Some(frame) = frame {
            stats.decode_ms_total += frame.started.elapsed().as_secs_f64() * 1000.0;
            if let Some(capture_ms) = frame.capture_ms {
                let screen_ms = shown_epoch_ms - capture_ms;
                stats.screen_ms_total += screen_ms;
                stats.screen_ms_max = stats.screen_ms_max.max(screen_ms);
                stats.screen_samples += 1;
            }
        }
        let now = Instant::now();
        let last = *stats.last_emit.get_or_insert(now);
        let elapsed = now.duration_since(last);
        if elapsed < STATS_INTERVAL {
            return;
        }
        let secs = elapsed.as_secs_f64();
        let _ = self.channel.send(FrameEvent::NativeStats {
            fps: (stats.frames as f64 / secs).round() as u32,
            decode_ms: if stats.frames > 0 { stats.decode_ms_total / stats.frames as f64 } else { 0.0 },
            kbps: (stats.bytes as f64 * 8.0 / secs / 1000.0).round() as u32,
            lag_ms: if stats.packets > 0 { stats.lag_ms_total / stats.packets as f64 } else { 0.0 },
            lag_max_ms: stats.lag_ms_max,
            lag_min_ms: stats.lag_ms_min.unwrap_or(0.0),
            screen_ms: if stats.screen_samples > 0 { stats.screen_ms_total / stats.screen_samples as f64 } else { 0.0 },
            screen_max_ms: stats.screen_ms_max,
            arrive_ms: if stats.arrive_samples > 0 { stats.arrive_ms_total / stats.arrive_samples as f64 } else { 0.0 },
        });
        if let Some(presenter) = &self.presenter {
            let pace = presenter.take_stats();
            let _ = self.channel.send(FrameEvent::PaceStats {
                shown_fps: (f64::from(pace.frames) / secs).round() as u32,
                arrive_jitter_ms: pace.arrive_jitter * 1000.0,
                shown_jitter_ms: pace.shown_jitter * 1000.0,
                wait_ms: pace.wait * 1000.0,
                smooth: presenter.is_generating(),
            });
        }
        let baseline = stats.lag_baseline;
        *stats = Stats {
            lag_baseline: baseline,
            last_emit: Some(now),
            ..Stats::default()
        };
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use objc2_core_video::CVPixelBufferCreate;

    fn frame(luma: u8) -> CFRetained<CVPixelBuffer> {
        let mut made = ptr::null_mut();
        unsafe {
            CVPixelBufferCreate(None, 1920, 1080, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, None, NonNull::from(&mut made));
            let made = CFRetained::from_raw(NonNull::new(made).unwrap());
            CVPixelBufferLockBaseAddress(&made, CVPixelBufferLockFlags::empty());
            for (plane, value, height) in [(0, luma, 1080), (1, 128, 540)] {
                let base = CVPixelBufferGetBaseAddressOfPlane(&made, plane) as *mut u8;
                base.write_bytes(value, CVPixelBufferGetBytesPerRowOfPlane(&made, plane) * height);
            }
            CVPixelBufferUnlockBaseAddress(&made, CVPixelBufferLockFlags::empty());
            made
        }
    }

    #[test]
    fn a_picture_is_a_jpeg_and_a_black_screen_is_not_kept() {
        let jpeg = picture(&frame(150)).unwrap();
        assert!(jpeg.starts_with(&[0xff, 0xd8]));
        assert!(picture(&frame(16)).is_none());
    }
}
