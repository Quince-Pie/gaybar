#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>

NSWindow *_Nonnull motionWindow(CGRect frame, CGFloat scale);
void captureGlass(CALayer *_Nonnull layer, int width, int height, NSString *_Nonnull path);
