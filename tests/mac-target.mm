// Something to record, for tests/mac-live.sh: a window over the whole screen that flashes white and
// beeps at the same moment, about once a second, and a smaller one in front of it. Prints what a
// recording request needs as one JSON line, then obeys a word per line on stdin:
//   move home cover uncover grow close menu quit
// and works the mouse and keyboard as a person would:
//   point X Y, click X Y (from the screen's top left), key CODE, or optionshift CODE
#import <AVFoundation/AVFoundation.h>
#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#include <cmath>
#include <cstdio>
#include <unistd.h>

// One flat colour, or white during a flash. Flat, so that any other pixel is one too many.
@interface Flat : NSView
@property(nonatomic, strong) NSColor *colour;
@property(nonatomic) BOOL lit;
@end
@implementation Flat
- (void)drawRect:(NSRect)area {
    [(self.lit ? NSColor.whiteColor : self.colour) setFill];
    NSRectFill(self.bounds);
}
@end

static NSWindow *window(NSRect frame, NSWindowStyleMask style, NSString *title, NSColor *colour) {
    NSWindow *made = [[NSWindow alloc] initWithContentRect:frame
                                                 styleMask:style
                                                   backing:NSBackingStoreBuffered
                                                     defer:NO];
    made.title = title;
    made.releasedWhenClosed = NO;
    made.colorSpace = NSColorSpace.sRGBColorSpace;
    Flat *view = [[Flat alloc] initWithFrame:NSMakeRect(0, 0, frame.size.width, frame.size.height)];
    view.colour = colour;
    made.contentView = view;
    return made;
}

static void post(CGEventRef event) {
    CGEventPost(kCGHIDEventTap, event);
    CFRelease(event);
    usleep(30000);
}

static NSColor *srgb(int red, int green, int blue) {
    return [NSColor colorWithSRGBRed:red / 255. green:green / 255. blue:blue / 255. alpha:1];
}

int main() {
    @autoreleasepool {
        [NSApplication sharedApplication];
        NSApp.activationPolicy = NSApplicationActivationPolicyRegular;
        NSScreen *screen = NSScreen.screens.firstObject;
        const NSRect full = screen.frame;
        NSWindow *back = window(full, NSWindowStyleMaskBorderless, @"Turin back", srgb(20, 60, 160));
        [back orderFrontRegardless];
        const auto titled = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                            NSWindowStyleMaskResizable | NSWindowStyleMaskMiniaturizable;
        __block NSWindow *target = window(NSMakeRect(160, 320, 480, 300), titled, @"Turin target", srgb(30, 160, 60));
        [target orderFrontRegardless];
        NSWindow *cover = window(NSMakeRect(360, 260, 420, 320), titled, @"Turin cover", srgb(200, 40, 40));
        [NSApp activate];

        AVAudioEngine *engine = [[AVAudioEngine alloc] init];
        AVAudioPlayerNode *player = [[AVAudioPlayerNode alloc] init];
        AVAudioFormat *format = [[AVAudioFormat alloc] initStandardFormatWithSampleRate:48000 channels:2];
        [engine attachNode:player];
        [engine connect:player to:engine.mainMixerNode format:format];
        NSError *error = nil;
        const BOOL sound = [engine startAndReturnError:&error];
        if (sound)
            [player play];
        else
            fprintf(stderr, "no sound: %s\n", error.description.UTF8String);
        AVAudioPCMBuffer *beep = [[AVAudioPCMBuffer alloc] initWithPCMFormat:format frameCapacity:4800];
        beep.frameLength = 4800;
        for (int i = 0; i < 4800; i++)
            for (int channel = 0; channel < 2; channel++)
                beep.floatChannelData[channel][i] = float(.4 * std::sin(2 * M_PI * 1000 * i / 48000.));

        // Decided a quarter of a second ahead, so that sound and picture meet.
        [NSTimer scheduledTimerWithTimeInterval:1.1
                                        repeats:YES
                                          block:^(NSTimer *) {
                                            const double at = CACurrentMediaTime() + .25;
                                            if (sound)
                                                [player scheduleBuffer:beep
                                                                atTime:[AVAudioTime timeWithHostTime:[AVAudioTime hostTimeForSeconds:at]]
                                                               options:0
                                                     completionHandler:nil];
                                            for (const double when : {.25, .35})
                                                dispatch_after(
                                                    dispatch_time(DISPATCH_TIME_NOW, int64_t(when * NSEC_PER_SEC)),
                                                    dispatch_get_main_queue(), ^{
                                                      for (NSWindow *shown in target ? @[ back, target ] : @[ back ]) {
                                                          ((Flat *)shown.contentView).lit = when < .3;
                                                          [shown.contentView setNeedsDisplay:YES];
                                                          [shown.contentView displayIfNeeded];
                                                      }
                                                    });
                                          }];

        const CGDirectDisplayID display = CGMainDisplayID();
        const CGRect bounds = CGDisplayBounds(display);
        const NSRect frame = target.frame;
        printf("{\"display\":%u,\"name\":\"%s\",\"width\":%.0f,\"height\":%.0f,\"scale\":%g,"
               "\"events\":%s,\"window\":%ld,\"x\":%.0f,\"y\":%.0f,\"w\":%.0f,\"h\":%.0f}\n",
               display, screen.localizedName.UTF8String, bounds.size.width, bounds.size.height,
               screen.backingScaleFactor, CGPreflightPostEventAccess() ? "true" : "false",
               long(target.windowNumber), frame.origin.x,
               bounds.size.height - NSMaxY(frame), frame.size.width, frame.size.height);
        fflush(stdout);

        dispatch_async(dispatch_get_global_queue(0, 0), ^{
          char line[64];
          while (fgets(line, sizeof line, stdin)) {
              NSString *word = [@(line) stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
              dispatch_async(dispatch_get_main_queue(), ^{
                if ([word isEqualToString:@"move"])
                    [target setFrameOrigin:NSMakePoint(target.frame.origin.x + 220, target.frame.origin.y - 120)];
                else if ([word isEqualToString:@"home"])
                    [target setFrame:frame display:YES];
                else if ([word hasPrefix:@"point "] || [word hasPrefix:@"click "]) {
                    NSArray<NSString *> *parts = [word componentsSeparatedByString:@" "];
                    const CGPoint at = CGPointMake(parts[1].doubleValue, parts[2].doubleValue);
                    const bool click = [word hasPrefix:@"click"];
                    // Two moves: a window that has just come up hears nothing of a pointer at rest.
                    for (const double nudge : {3., 0.})
                        post(CGEventCreateMouseEvent(nullptr, kCGEventMouseMoved,
                                                     CGPointMake(at.x + nudge, at.y), kCGMouseButtonLeft));
                    if (click)
                        for (const CGEventType type : {kCGEventLeftMouseDown, kCGEventLeftMouseUp})
                            post(CGEventCreateMouseEvent(nullptr, type, at, kCGMouseButtonLeft));
                } else if ([word hasPrefix:@"key "] || [word hasPrefix:@"optionshift "]) {
                    const auto code = CGKeyCode([word componentsSeparatedByString:@" "][1].intValue);
                    const bool chord = [word hasPrefix:@"option"];
                    for (const bool down : {true, false}) {
                        CGEventRef event = CGEventCreateKeyboardEvent(nullptr, code, down);
                        // Said for a plain key too: it would come with the last chord's.
                        CGEventSetFlags(event, chord ? kCGEventFlagMaskAlternate | kCGEventFlagMaskShift
                                                     : CGEventFlags(0));
                        post(event);
                    }
                } else if ([word isEqualToString:@"cover"]) {
                    [cover setFrameOrigin:NSMakePoint(target.frame.origin.x + 120, target.frame.origin.y - 40)];
                    [cover orderFrontRegardless];
                } else if ([word isEqualToString:@"uncover"])
                    [cover orderOut:nil];
                else if ([word isEqualToString:@"grow"])
                    [target setContentSize:NSMakeSize(720, 420)];
                else if ([word isEqualToString:@"close"]) {
                    [target close];
                    target = nil; // gone, not just hidden
                }
                else if ([word isEqualToString:@"menu"]) {
                    NSMenu *menu = [[NSMenu alloc] initWithTitle:@""];
                    for (int i = 0; i < 6; i++)
                        [menu addItemWithTitle:@"A menu item to look for" action:nil keyEquivalent:@""];
                    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_global_queue(0, 0), ^{
                      CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopCommonModes, ^{ [menu cancelTracking]; });
                      CFRunLoopWakeUp(CFRunLoopGetMain());
                    });
                    [menu popUpMenuPositioningItem:nil atLocation:NSMakePoint(120, 200) inView:target.contentView];
                } else if ([word isEqualToString:@"quit"])
                    exit(0);
              });
          }
          exit(0);
        });
        [NSApp run];
    }
}
