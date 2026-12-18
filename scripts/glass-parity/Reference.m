// Capture an isolated AppKit fixture. No screen recording, global defaults
// changes, accessibility permission or events outside this window are needed.
// Build with the Command Line Tools on macOS 27.
#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>

static BOOL active;
static CGFloat density;

// SSH doesn't give an app key-window status. Drive the two appearance inputs
// explicitly, without activating the application or changing the display mode.
@interface ReferenceWindow : NSWindow
@end
@implementation ReferenceWindow
- (BOOL)isKeyWindow
{
    return active;
}
- (BOOL)isMainWindow
{
    return active;
}
- (BOOL)_hasActiveAppearance
{
    return active;
}
- (BOOL)_isKeyWindowIgnoringFocus
{
    return active;
}
- (BOOL)_isKeyWindow
{
    return active;
}
- (BOOL)isInKeyWindow
{
    return active;
}
- (CGFloat)backingScaleFactor
{
    return density;
}
@end

static void settle(double seconds)
{
    [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:seconds]];
    [CATransaction flush];
}

static NSData *render(CALayer *layer, int w, int h, NSString *early)
{
    id<MTLDevice> gpu = MTLCreateSystemDefaultDevice();
    id<MTLCommandQueue> queue = [gpu newCommandQueue];
    MTLTextureDescriptor *desc =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                           width:w
                                                          height:h
                                                       mipmapped:NO];
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    desc.storageMode = MTLStorageModeShared;
    id<MTLTexture> target = [gpu newTextureWithDescriptor:desc];
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CARenderer *renderer =
        [CARenderer rendererWithMTLTexture:target
                                   options:@{
                                       kCARendererColorSpace : (__bridge id)space,
                                       kCARendererMetalCommandQueue : queue
                                   }];
    CGColorSpaceRelease(space);
    if (!queue || !target || !renderer)
        return nil;
    CALayer *root = [CALayer layer];
    root.anchorPoint = root.position = CGPointZero;
    root.bounds = CGRectMake(0, 0, w / density, h / density);
    root.transform = CATransform3DMakeScale(density, density, 1);
    [root addSublayer:layer];
    renderer.layer = root;
    renderer.bounds = CGRectMake(0, 0, w, h);
    NSMutableData *data = [NSMutableData dataWithLength:(size_t)w * h * 4];
    CFTimeInterval start = CACurrentMediaTime();
    for (int i = 0; i < 8; ++i) {
        [CATransaction flush];
        [renderer beginFrameAtTime:start + i * .15 timeStamp:NULL];
        [renderer addUpdateRect:renderer.bounds];
        [renderer render];
        [renderer endFrame];
        id<MTLCommandBuffer> done = [queue commandBuffer];
        [done commit];
        [done waitUntilCompleted];
        if (done.status != MTLCommandBufferStatusCompleted)
            return nil;
        // At the third frame a single view is still analytic. At the
        // eighth its geometry has satisfied the SDF cache age test.
        if (i == 2 || i == 7) {
            [target getBytes:data.mutableBytes
                 bytesPerRow:4 * w
                  fromRegion:MTLRegionMake2D(0, 0, w, h)
                 mipmapLevel:0];
            if (i == 2 && ![data writeToFile:early atomically:YES])
                return nil;
        }
    }
    return data;
}

#ifdef GB_MOTION_REFERENCE
#import "Motion.h"

NSWindow *motionWindow(CGRect frame, CGFloat scale)
{
    active = YES;
    density = scale;
    ReferenceWindow *window = [[ReferenceWindow alloc] initWithContentRect:frame
                                                                 styleMask:NSWindowStyleMaskTitled
                                                                   backing:NSBackingStoreBuffered
                                                                     defer:NO];
    window.alphaValue = 0;
    window.ignoresMouseEvents = YES;
    return window;
}

void captureGlass(CALayer *layer, int width, int height, NSString *path)
{
    NSData *result = render(layer, width, height, [path stringByAppendingString:@".early"]);
    if (![result writeToFile:path atomically:YES])
        exit(5);
}
#else
static NSGlassEffectView *glass(NSRect rect, int kind, double radius)
{
    NSGlassEffectView *g = [[NSGlassEffectView alloc] initWithFrame:rect];
    g.cornerRadius = radius;
    g.style = ((kind - 1) & 2) ? NSGlassEffectViewStyleClear : NSGlassEffectViewStyleRegular;
    return g;
}

static BOOL hasLayer(CALayer *layer, NSString *name)
{
    if ([layer.name isEqualToString:name])
        return YES;
    for (CALayer *child in layer.sublayers)
        if (hasLayer(child, name))
            return YES;
    return NO;
}

static void interact(NSWindow *window, NSButton *button, int mode, double fx, double fy)
{
    if (!mode)
        return;
    NSRect r = button.frame;
    NSPoint point =
        NSMakePoint(r.origin.x + fx * r.size.width, r.origin.y + (1. - fy) * r.size.height);
    NSEvent *enter = [NSEvent enterExitEventWithType:NSEventTypeMouseEntered
                                            location:point
                                       modifierFlags:0
                                           timestamp:NSProcessInfo.processInfo.systemUptime
                                        windowNumber:window.windowNumber
                                             context:nil
                                         eventNumber:1
                                      trackingNumber:0
                                            userData:NULL];
    BOOL found = NO;
    for (NSTrackingArea *area in button.trackingAreas) {
        if ([area.owner respondsToSelector:@selector(mouseEntered:)]) {
            [area.owner mouseEntered:enter];
            found = YES;
        }
    }
    if (!found)
        exit(3);
    if (mode == 2)
        [button highlight:YES];
    if (mode == 3) {
        settle(.25);
        NSEvent *down = [NSEvent mouseEventWithType:NSEventTypeLeftMouseDown
                                           location:point
                                      modifierFlags:0
                                          timestamp:NSProcessInfo.processInfo.systemUptime
                                       windowNumber:window.windowNumber
                                            context:nil
                                        eventNumber:0
                                         clickCount:1
                                           pressure:1];
        [window sendEvent:down];
    }
    settle(mode == 3 ? .8 : .25);
    if (mode == 3 && !hasLayer(button.layer, @"FlexInteraction.LittleGlow")) {
        fprintf(stderr, "AppKit did not start the mouse interaction\n");
        exit(3);
    }
}

int main(int argc, const char **argv)
{
    @autoreleasepool {
        if (argc != 17)
            return 2;
        int kind = atoi(argv[1]), mode = atoi(argv[2]);
        density = atof(argv[3]);
        double gap = atof(argv[4]), radius = atof(argv[5]);
        if (!(density >= 1 && density <= 2) || kind < 1 || kind > 8 || mode < 0 || mode > 3)
            return 2;
        int canvas = atoi(argv[10]);
        if (canvas != 68 && canvas != 100 && canvas != 136)
            return 2;
        int w = (int)(320 * density), h = (int)(canvas * density);
        active = kind <= 4;
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        [NSApp finishLaunching];
        NSApp.appearance = [NSAppearance
            appearanceNamed:kind % 2 ? NSAppearanceNameAqua : NSAppearanceNameDarkAqua];
        NSRect bounds = NSMakeRect(0, 0, 320, canvas);
        NSWindow *window = [[ReferenceWindow alloc] initWithContentRect:bounds
                                                              styleMask:NSWindowStyleMaskTitled
                                                                backing:NSBackingStoreBuffered
                                                                  defer:NO];
        window.alphaValue = 0;
        window.ignoresMouseEvents = YES;
        window.acceptsMouseMovedEvents = YES;
        NSView *root = [[NSView alloc] initWithFrame:bounds];
        root.wantsLayer = YES;
        NSView *background = [[NSView alloc] initWithFrame:bounds];
        background.wantsLayer = YES;
        NSData *data = [NSData dataWithContentsOfFile:@(argv[6])];
        if (data.length != (size_t)w * h * 4)
            return 2;
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CGDataProviderRef source = CGDataProviderCreateWithCFData((__bridge CFDataRef)data);
        CGImageRef image = CGImageCreate(w, h, 8, 32, w * 4, srgb,
                                         kCGImageAlphaPremultipliedLast | kCGBitmapByteOrderDefault,
                                         source, NULL, false, kCGRenderingIntentDefault);
        background.layer.contents = (__bridge id)image;
        CGImageRelease(image);
        CGDataProviderRelease(source);
        CGColorSpaceRelease(srgb);
        [root addSubview:background];

        NSButton *button = nil;
        double width = atof(argv[8]), height = atof(argv[9]);
        NSRect single = NSMakeRect(atof(argv[11]), canvas - height - atof(argv[12]), width, height);
        if (mode) {
            button = [[NSButton alloc] initWithFrame:single];
            button.title = @"";
            button.bezelStyle = NSBezelStyleGlass;
            button.controlSize = NSControlSizeLarge;
            [root addSubview:button];
        } else if (gap >= 0) {
            NSGlassEffectContainerView *container =
                [[NSGlassEffectContainerView alloc] initWithFrame:bounds];
            container.spacing = 30;
            NSView *pair = [[NSView alloc] initWithFrame:bounds];
            [pair addSubview:glass(NSMakeRect(80 - gap / 2, 14, 80, 40), kind, radius)];
            [pair addSubview:glass(NSMakeRect(160 + gap / 2, 14, 80, 40), kind, radius)];
            container.contentView = pair;
            [root addSubview:container];
        } else {
            [root addSubview:glass(single, kind, radius)];
        }
        window.contentView = root;
        [window orderBack:nil];
        settle(.35);
        if (button)
            interact(window, button, mode, atof(argv[13]), atof(argv[14]));
        NSData *result = render(root.layer, w, h, [@(argv[7]) stringByAppendingString:@".early"]);
        return [result writeToFile:@(argv[7]) atomically:YES] ? 0 : 1;
    }
}
#endif
