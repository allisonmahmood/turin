// The screen and devices of a recording: ScreenCaptureKit for the picture, what plays and the
// microphone, AVFoundation for the camera. See capture-sources.h.
#include "capture-sources.h"
#include "recording-layout.h"
#include <array>
#include <cmath>
#include <unistd.h>
#include <utility>
#import <AVFoundation/AVFoundation.h>
#import <AppKit/AppKit.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>

namespace {
// What Apple's H.264 encoder takes: level 5.2. Larger screens are scaled down to fit.
constexpr QSize largest(4096, 2304);
// How long ScreenCaptureKit gets to notice that Turin has a window up, and how often it is asked.
constexpr int askAgain = 30;
constexpr int64_t askEvery = 100 * NSEC_PER_MSEC;
// Pictures further apart than this are of a screen that was still, and one of those is no older
// than this when it arrives. See drawnAt().
constexpr double stillFor = .1, underway = .05;

// `size` scaled down to what the encoder takes, with even sides.
QSize encodable(QSizeF size) {
    if (size.width() > largest.width() || size.height() > largest.height())
        size.scale(largest, Qt::KeepAspectRatio);
    return {std::max(2, int(std::lround(size.width())) / 2 * 2),
            std::max(2, int(std::lround(size.height())) / 2 * 2)};
}

bool windowExists(CGWindowID window) {
    NSArray *found = CFBridgingRelease(
        CGWindowListCopyWindowInfo(kCGWindowListOptionIncludingWindow, window));
    return found.count > 0;
}

// Why the capture ended, for the user; nothing when they ended it from macOS's own menu. `window`
// is the one recorded, or 0.
QString describe(NSError *error, CGWindowID window) {
    if (window && !windowExists(window))
        return "The window closed, so Turin stopped recording.";
    if ([error.domain isEqualToString:SCStreamErrorDomain]) {
        if (error.code == SCStreamErrorUserStopped)
            return {};
        if (error.code == SCStreamErrorUserDeclined)
            return "Turin needs the Screen Recording permission. Turn it on in System Settings > "
                   "Privacy & Security > Screen Recording, then reopen Turin.";
    }
    return QString("macOS stopped the capture, so Turin stopped recording: %1")
        .arg(QString::fromNSString(error.localizedDescription ?: @"no reason given"));
}
} // namespace

// Hands what ScreenCaptureKit and the camera deliver, and their ends, to blocks. All on one queue.
@interface TurinCaptureSink
    : NSObject <SCStreamOutput, SCStreamDelegate, AVCaptureVideoDataOutputSampleBufferDelegate>
@property(nonatomic, copy) void (^screen)(CMSampleBufferRef);
@property(nonatomic, copy) void (^sound)(CMSampleBufferRef, BOOL microphone);
@property(nonatomic, copy) void (^camera)(CMSampleBufferRef);
// Called on a thread of ScreenCaptureKit's, unlike the rest.
@property(copy) void (^ended)(NSError *);
@end

@implementation TurinCaptureSink
- (void)stream:(SCStream *)stream
    didOutputSampleBuffer:(CMSampleBufferRef)samples
                   ofType:(SCStreamOutputType)type {
    if (!CMSampleBufferIsValid(samples) || !CMSampleBufferDataIsReady(samples))
        return;
    if (type == SCStreamOutputTypeScreen) {
        if (self.screen)
            self.screen(samples);
    } else if (self.sound) {
        self.sound(samples, type == SCStreamOutputTypeMicrophone);
    }
}
- (void)stream:(SCStream *)stream didStopWithError:(NSError *)error {
    // Read once: stopping clears it from another thread.
    if (void (^ended)(NSError *) = self.ended)
        ended(error);
}
- (void)captureOutput:(AVCaptureOutput *)output
    didOutputSampleBuffer:(CMSampleBufferRef)samples
           fromConnection:(AVCaptureConnection *)connection {
    if (self.camera)
        self.camera(samples);
}
@end

namespace {
class LiveSources final : public CaptureSources, public std::enable_shared_from_this<LiveSources> {
  public:
    LiveSources(dispatch_queue_t queue, const RecordRequest &request) : queue(queue), request(request) {}

    void start(Events told) override {
        events = std::move(told);
        // One question at a time, and the countdown waits for the answers: nothing the user was
        // told would be recorded is ever missing from the file.
        allow(AVMediaTypeAudio, request.mic, "microphone", [this] {
            allow(AVMediaTypeVideo, request.camera, "camera", [this] { find(askAgain); });
        });
    }

    void stop() override {
        stopped = true;
        sink.screen = nil;
        sink.sound = nil;
        sink.camera = nil;
        sink.ended = nil;
        writer.reset();
        [stream stopCaptureWithCompletionHandler:nil];
        stream = nil;
        if (looking)
            dispatch_source_cancel(looking);
        looking = nil;
        for (id observer in observers)
            [NSNotificationCenter.defaultCenter removeObserver:observer];
        observers = nil;
        if (AVCaptureSession *closing = std::exchange(session, nil))
            dispatch_async(camera, ^{ [closing stopRunning]; });
    }

  private:
    // `then` on the queue once Turin may use the device, or right away when none is wanted.
    void allow(AVMediaType kind, const QString &device, const char *name, std::function<void()> then) {
        if (stopped)
            return;
        if (device.isEmpty())
            return then();
        // Kept until macOS answers, here and below: a recording cancelled meanwhile is over.
        const auto self = shared_from_this();
        [AVCaptureDevice
            requestAccessForMediaType:kind
                    completionHandler:^(BOOL granted) {
                      dispatch_async(self->queue, [self, granted, name, then] {
                          if (self->stopped)
                              return;
                          if (granted)
                              return then();
                          self->end(QString("Turin isn't allowed to use the %1. Allow it in System "
                                            "Settings > Privacy & Security > %2, or record without it.")
                                        .arg(name, QString(name).replace(0, 1, QChar(name[0]).toUpper())));
                      });
                    }];
    }

    void end(const QString &problem) {
        if (stopped)
            return;
        const auto ended = events.ended;
        ended(problem);
    }

    // Asks what there is to capture, up to `tries` times until Turin itself is listed.
    void find(int tries) {
        const auto self = shared_from_this();
        [SCShareableContent
            getShareableContentExcludingDesktopWindows:NO
                                   onScreenWindowsOnly:NO
                                     completionHandler:^(SCShareableContent *content, NSError *error) {
                                       dispatch_async(self->queue, [self, content, error, tries] {
                                           if (self->stopped)
                                               return;
                                           if (!content)
                                               return self->end(describe(error, 0));
                                           self->request.window ? self->captureWindow(content)
                                                                : self->captureArea(content, tries);
                                       });
                                     }];
    }

    void captureWindow(SCShareableContent *content) {
        for (SCWindow *window in content.windows)
            if (window.windowID == request.window) {
                SCContentFilter *filter =
                    [[SCContentFilter alloc] initWithDesktopIndependentWindow:window];
                const double scale = filter.pointPixelScale;
                return look(filter, encodable(QSizeF(window.frame.size.width * scale,
                                                     window.frame.size.height * scale)));
            }
        end("That window has closed; pick another.");
    }

    // Looks at the window once before it is recorded. A movie has no transparency, so something
    // must fill what is outside its round corners, and beside it when it is resized: the colour it
    // has along its top, which is how it would go on. How round they are goes with the recording,
    // whose frame then never shows that either.
    void look(SCContentFilter *filter, QSize size) {
        SCStreamConfiguration *configuration = [[SCStreamConfiguration alloc] init];
        configuration.width = size_t(size.width());
        configuration.height = size_t(size.height());
        configuration.pixelFormat = kCVPixelFormatType_32BGRA;
        configuration.colorSpaceName = kCGColorSpaceSRGB;
        configuration.ignoreShadowsSingleWindow = YES;
        configuration.showsCursor = NO;
        const auto self = shared_from_this();
        [SCScreenshotManager
            captureSampleBufferWithFilter:filter
                            configuration:configuration
                        completionHandler:^(CMSampleBufferRef samples, NSError *) {
                          Edge edge;
                          if (CVPixelBufferRef seen = samples ? CMSampleBufferGetImageBuffer(samples) : nullptr)
                              edge = edgeOf(seen);
                          dispatch_async(self->queue, [self, filter, size, edge] {
                              if (!self->stopped)
                                  self->capture(filter, size, CGRectNull, edge);
                          });
                        }];
    }

    // How round a window's corners are, as a share of its width, and its colour just inside the top
    // left one. Square and black for what isn't known, or is no window.
    struct Edge {
        double corner = 0;
        std::array<CGFloat, 3> rgb{};
    };
    static Edge edgeOf(CVPixelBufferRef seen) {
        CVPixelBufferLockBaseAddress(seen, kCVPixelBufferLock_ReadOnly);
        const auto *pixels = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddress(seen));
        const size_t stride = CVPixelBufferGetBytesPerRow(seen), width = CVPixelBufferGetWidth(seen),
                     height = CVPixelBufferGetHeight(seen);
        const auto at = [&](size_t x, size_t y) { return pixels + y * stride + x * 4; };
        // The first row starts where the arc ends.
        size_t start = 0;
        while (start < width / 4 && at(start, 0)[3] < 250)
            ++start;
        Edge found;
        // Below the light line macOS draws along a window's top.
        const size_t x = start + 4, y = std::min<size_t>(6, height - 1);
        if (start < width / 4 && x < width && at(x, y)[3] >= 250) {
            const uint8_t *bgra = at(x, y);
            found = {double(start) / double(width), {bgra[2] / 255., bgra[1] / 255., bgra[0] / 255.}};
        }
        CVPixelBufferUnlockBaseAddress(seen, kCVPixelBufferLock_ReadOnly);
        return found;
    }

    void captureArea(SCShareableContent *content, int tries) {
        SCDisplay *display = nil;
        for (SCDisplay *candidate in content.displays)
            if (candidate.displayID == request.display)
                display = candidate;
        const QRect now = QRectF::fromCGRect(CGDisplayBounds(request.display)).toRect();
        if (!display || now != request.monitorLogical)
            return end("The display changed; pick the area again.");
        // Turin.app and this process, which are one app to macOS.
        NSMutableArray<SCRunningApplication *> *turin = [NSMutableArray array];
        bool listed = false;
        for (SCRunningApplication *app in content.applications) {
            const bool here = app.processID == getpid();
            listed |= here;
            if (here || app.processID == getppid() ||
                [app.bundleIdentifier isEqualToString:NSBundle.mainBundle.bundleIdentifier])
                [turin addObject:app];
        }
        if (!listed) {
            // It would show the countdown and the HUD. A window that has only just come up may
            // take a moment to be known.
            if (tries <= 1)
                return end("macOS wouldn't leave Turin's own windows out of the recording, so it "
                           "didn't start. Try again.");
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, askEvery), queue,
                           [self = shared_from_this(), tries] {
                               if (!self->stopped)
                                   self->find(tries - 1);
                           });
            return;
        }
        SCContentFilter *filter = [[SCContentFilter alloc] initWithDisplay:display
                                                     excludingApplications:turin
                                                          exceptingWindows:@[]];
        // The menu bar belongs to the picture of a screen; without this macOS 14 and later drop it.
        filter.includeMenuBar = YES;
        const QRect native = encodedArea(request);
        capture(filter, encodable(QSizeF(native.size())),
                CGRectMake(native.x() / request.scale, native.y() / request.scale,
                           native.width() / request.scale, native.height() / request.scale),
                {});
    }

    // Records `part` of what `filter` lets through, all of it for none.
    void capture(SCContentFilter *filter, QSize size, CGRect part, const Edge &edge) {
        writer = events.sized(size, edge.corner);
        if (!writer)
            return;
        SCStreamConfiguration *configuration = [[SCStreamConfiguration alloc] init];
        configuration.width = size_t(size.width());
        configuration.height = size_t(size.height());
        if (!CGRectIsNull(part))
            configuration.sourceRect = part;
        configuration.captureResolution = SCCaptureResolutionBest;
        configuration.scalesToFit = YES;
        configuration.preservesAspectRatio = YES;
        configuration.minimumFrameInterval = CMTimeMake(1, 60);
        configuration.queueDepth = 8;
        configuration.showsCursor = YES;
        // The encoder's own format, in the colours the movie says it has (movie-writer.mm). A
        // wide-gamut display's pixels would come out oversaturated under that label.
        configuration.pixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
        configuration.colorSpaceName = kCGColorSpaceSRGB;
        configuration.colorMatrix = kCGDisplayStreamYCbCrMatrix_ITU_R_709_2;
        // The configuration doesn't keep it.
        const auto [red, green, blue] = edge.rgb;
        background = (__bridge_transfer id)CGColorCreateSRGB(red, green, blue, 1);
        configuration.backgroundColor = (__bridge CGColorRef)background;
        configuration.ignoreShadowsSingleWindow = YES;
        configuration.includeChildWindows = YES;
        configuration.capturesAudio = request.desktopAudio;
        configuration.excludesCurrentProcessAudio = YES;
        configuration.sampleRate = 48000;
        configuration.channelCount = 2;
        if (!request.mic.isEmpty()) {
            configuration.captureMicrophone = YES;
            configuration.microphoneCaptureDeviceID = request.mic.toNSString();
        }

        const std::weak_ptr<MovieWriter> movie = writer;
        const std::weak_ptr<LiveSources> weak = weak_from_this();
        sink = [[TurinCaptureSink alloc] init];
        __block CMTime previous = kCMTimeInvalid;
        sink.screen = ^(CMSampleBufferRef samples) {
          // A frame comes at every interval, but only a complete one is a new picture.
          NSArray *attached =
              (__bridge NSArray *)CMSampleBufferGetSampleAttachmentsArray(samples, false);
          CVPixelBufferRef picture = CMSampleBufferGetImageBuffer(samples);
          if (!picture || [attached.firstObject[SCStreamFrameInfoStatus] integerValue] !=
                              SCFrameStatusComplete)
              return;
          const CMTime stamped = CMSampleBufferGetPresentationTimeStamp(samples);
          const CMTime at = drawnAt(stamped, CMClockGetTime(CMClockGetHostTimeClock()), previous);
          previous = stamped;
          if (const auto to = movie.lock())
              to->showScreen(picture, at);
        };
        sink.sound = ^(CMSampleBufferRef samples, BOOL microphone) {
          if (const auto to = movie.lock())
              to->hear(microphone ? MovieWriter::Sound::Microphone : MovieWriter::Sound::Desktop, samples);
        };
        const CGWindowID window = request.window;
        sink.ended = ^(NSError *error) {
          if (const auto self = weak.lock())
              dispatch_async(self->queue, [self, error, window] { self->end(describe(error, window)); });
        };

        stream = [[SCStream alloc] initWithFilter:filter configuration:configuration delegate:sink];
        NSError *error = nil;
        bool ready = [stream addStreamOutput:sink
                                        type:SCStreamOutputTypeScreen
                          sampleHandlerQueue:queue
                                       error:&error];
        if (request.desktopAudio)
            ready = ready && [stream addStreamOutput:sink
                                                type:SCStreamOutputTypeAudio
                                  sampleHandlerQueue:queue
                                               error:&error];
        if (!request.mic.isEmpty())
            ready = ready && [stream addStreamOutput:sink
                                                type:SCStreamOutputTypeMicrophone
                                  sampleHandlerQueue:queue
                                               error:&error];
        if (!ready)
            return end(describe(error, window));
        [stream startCaptureWithCompletionHandler:^(NSError *failure) {
          if (!failure)
              return;
          if (const auto self = weak.lock())
              dispatch_async(self->queue, [self, failure, window] { self->end(describe(failure, window)); });
        }];
        if (window) {
            // A window that has gone may just send no more pictures.
            looking = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);
            dispatch_source_set_timer(looking, DISPATCH_TIME_NOW, NSEC_PER_SEC / 4, NSEC_PER_SEC / 20);
            dispatch_source_set_event_handler(looking, ^{
              if (const auto self = weak.lock(); self && !windowExists(window))
                  self->end(describe(nil, window));
            });
            dispatch_resume(looking);
        }
        if (!request.mic.isEmpty())
            watch(request.mic, "microphone");
        if (!request.camera.isEmpty())
            openCamera();
    }

    void openCamera() {
        AVCaptureDevice *device = [AVCaptureDevice deviceWithUniqueID:request.camera.toNSString()];
        NSError *error = nil;
        AVCaptureDeviceInput *input =
            device ? [AVCaptureDeviceInput deviceInputWithDevice:device error:&error] : nil;
        AVCaptureVideoDataOutput *output = [[AVCaptureVideoDataOutput alloc] init];
        session = [[AVCaptureSession alloc] init];
        if (!input || ![session canAddInput:input] || ![session canAddOutput:output])
            return end(QString("Turin couldn't open the camera%1.")
                           .arg(error ? ": " + QString::fromNSString(error.localizedDescription) : ""));
        [session beginConfiguration];
        [session addInput:input];
        [session addOutput:output];
        // It is shown in a corner: 720p is more than an export ever uses.
        if ([session canSetSessionPreset:AVCaptureSessionPreset1280x720])
            session.sessionPreset = AVCaptureSessionPreset1280x720;
        output.alwaysDiscardsLateVideoFrames = NO;
        output.videoSettings =
            @{(id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)};
        [output setSampleBufferDelegate:sink queue:queue];
        [session commitConfiguration];
        AVCaptureSession *opened = session;
        const std::weak_ptr<MovieWriter> movie = writer;
        sink.camera = ^(CMSampleBufferRef samples) {
          CVPixelBufferRef picture = CMSampleBufferGetImageBuffer(samples);
          const auto to = movie.lock();
          if (!picture || !to)
              return;
          // The camera keeps a clock of its own; every other time is the host's.
          CMTime at = CMSampleBufferGetPresentationTimeStamp(samples);
          if (CMClockRef clock = opened.synchronizationClock)
              at = CMSyncConvertTime(at, clock, CMClockGetHostTimeClock());
          to->showCamera(picture, at);
        };
        watch(request.camera, "camera");
        observe(AVCaptureSessionRuntimeErrorNotification, session, "camera");
        dispatch_async(camera, ^{ [opened startRunning]; });
    }

    // Ends the recording when the device goes: what was recorded up to then is kept.
    void watch(const QString &id, const char *name) {
        if (AVCaptureDevice *device = [AVCaptureDevice deviceWithUniqueID:id.toNSString()])
            observe(AVCaptureDeviceWasDisconnectedNotification, device, name);
    }
    void observe(NSNotificationName notification, id of, const char *name) {
        const std::weak_ptr<LiveSources> weak = weak_from_this();
        id observer = [NSNotificationCenter.defaultCenter
            addObserverForName:notification
                        object:of
                         queue:nil
                    usingBlock:^(NSNotification *) {
                      if (const auto self = weak.lock())
                          dispatch_async(self->queue, [self, name] {
                              self->end(QString("The %1 stopped, so Turin stopped recording.").arg(name));
                          });
                    }];
        observers = [observers ?: @[] arrayByAddingObject:observer];
    }

    dispatch_queue_t queue;
    RecordRequest request;
    Events events;
    std::shared_ptr<MovieWriter> writer;
    TurinCaptureSink *sink = nil;
    SCStream *stream = nil;
    id background = nil; // a CGColor, for as long as the stream may ask for it
    AVCaptureSession *session = nil;
    // Opening and closing a camera each take up to a second, which nothing else waits for. In
    // their order, so one closed while it opens doesn't stay on.
    dispatch_queue_t camera = dispatch_queue_create("dev.omacap.camera", DISPATCH_QUEUE_SERIAL);
    NSArray *observers = nil;
    dispatch_source_t looking = nil; // whether the window is still there
    bool stopped = false;
};
} // namespace

// When something redraws that the recording leaves out, such as the time in Turin's own HUD,
// ScreenCaptureKit starts a picture, holds it until one of the recorded things changes too, and
// hands it over with the time it started: up to a second before what it shows, and before the
// sound of it. After a still moment the arrival is therefore the better witness. While pictures
// keep coming nothing is held, and on a busy Mac they arrive late with stamps that are right.
CMTime drawnAt(CMTime stamped, CMTime arrived, CMTime previous) {
    if (CMTIME_IS_VALID(previous) && CMTimeGetSeconds(CMTimeSubtract(stamped, previous)) <= stillFor)
        return stamped;
    return CMTimeMaximum(stamped, CMTimeSubtract(arrived, CMTimeMakeWithSeconds(underway, 90000)));
}

std::shared_ptr<CaptureSources> liveSources(dispatch_queue_t queue, const RecordRequest &request) {
    return std::make_shared<LiveSources>(queue, request);
}
