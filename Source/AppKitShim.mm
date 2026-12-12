#import "AppKitShim.h"
#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#import <Metal/Metal.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <objc/runtime.h>

@class ShimNSWindow;

@interface ShimNSEvent : NSObject
@property (nonatomic, assign) NSUInteger type;
@property (nonatomic, assign) CGPoint locationInWindow;
@property (nonatomic, assign) NSUInteger modifierFlags;
@property (nonatomic, assign) NSTimeInterval timestamp;
@property (nonatomic, assign) NSInteger buttonNumber;
@property (nonatomic, assign) NSInteger clickCount;
@property (nonatomic, assign) CGFloat scrollingDeltaX;
@property (nonatomic, assign) CGFloat scrollingDeltaY;
@property (nonatomic, assign) BOOL hasPreciseScrollingDeltas;
@property (nonatomic, copy) NSString* characters;
@property (nonatomic, copy) NSString* charactersIgnoringModifiers;
@property (nonatomic, assign) unsigned short keyCode;
- (CGFloat)deltaX;
- (CGFloat)deltaY;
@end

@implementation ShimNSEvent
- (CGFloat)deltaX { return self.scrollingDeltaX; }
- (CGFloat)deltaY { return self.scrollingDeltaY; }
@end

@interface ShimNSWindow : NSObject
@property (nonatomic, weak) UIView* backingView;
@property (nonatomic, strong) id firstResponder;
- (CGRect)frame;
- (CGFloat)backingScaleFactor;
- (BOOL)makeFirstResponder:(id)responder;
- (CGPoint)mouseLocationOutsideOfEventStream;
@end

@implementation ShimNSWindow
- (CGRect)frame {
    return self.backingView ? [self.backingView convertRect:self.backingView.bounds toView:nil] : CGRectZero;
}
- (CGFloat)backingScaleFactor {
    return [UIScreen mainScreen].scale;
}
- (BOOL)makeFirstResponder:(id)responder {
    self.firstResponder = responder;
    return YES;
}
- (CGPoint)mouseLocationOutsideOfEventStream {
    return CGPointZero;
}
@end

// Inherit directly from UIView so addSubview / layout calls never throw unrecognized selector
@interface ShimNSView : UIView
@property (nonatomic, strong) ShimNSWindow* shimWindow;
@property (nonatomic, assign) BOOL wantsLayer;
- (BOOL)isFlipped;
- (void)setNeedsDisplay:(BOOL)flag;
- (void)setNeedsDisplayInRect:(CGRect)invalidRect;
- (void)dispatchEventSelector:(SEL)sel withEvent:(ShimNSEvent*)event;
@end

@implementation ShimNSView
- (instancetype)initWithFrame:(CGRect)frameRect {
    if (self = [super initWithFrame:frameRect]) {
        self.backgroundColor = [UIColor clearColor];
        self.clipsToBounds = YES;
        self.userInteractionEnabled = YES;
        self.multipleTouchEnabled = YES;
        _wantsLayer = YES;
    }
    return self;
}

- (BOOL)isFlipped { return YES; }

- (void)setNeedsDisplay:(BOOL)flag {
    if (flag) {
        [super setNeedsDisplay];
        [self.layer setNeedsDisplay];
    }
}

- (void)setNeedsDisplayInRect:(CGRect)invalidRect {
    [super setNeedsDisplayInRect:invalidRect];
    [self.layer setNeedsDisplayInRect:invalidRect];
}

- (void)dispatchEventSelector:(SEL)sel withEvent:(ShimNSEvent*)event {
    UIView* target = (self.subviews.lastObject != nil) ? self.subviews.lastObject : self;
    if ([target respondsToSelector:sel]) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Warc-performSelector-leaks"
        [target performSelector:sel withObject:event];
#pragma clang diagnostic pop
    }
}
@end

static void EnsureAppKitRuntimeShimsRegistered(void) {
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        if (!objc_getClass("NSView")) {
            if (Class cls = objc_allocateClassPair([ShimNSView class], "NSView", 0))
                objc_registerClassPair(cls);
        }
        if (!objc_getClass("NSWindow")) {
            if (Class cls = objc_allocateClassPair([ShimNSWindow class], "NSWindow", 0))
                objc_registerClassPair(cls);
        }
        if (!objc_getClass("NSEvent")) {
            if (Class cls = objc_allocateClassPair([ShimNSEvent class], "NSEvent", 0))
                objc_registerClassPair(cls);
        }
        if (!objc_getClass("NSColor")) {
            if (Class cls = objc_allocateClassPair([UIColor class], "NSColor", 0))
                objc_registerClassPair(cls);
        }
        if (!objc_getClass("NSFont")) {
            if (Class cls = objc_allocateClassPair([UIFont class], "NSFont", 0))
                objc_registerClassPair(cls);
        }
        if (!objc_getClass("NSImage")) {
            if (Class cls = objc_allocateClassPair([UIImage class], "NSImage", 0))
                objc_registerClassPair(cls);
        }
    });
}

// FIX: Force register AppKit shims immediately when the dynamic framework is loaded into memory
__attribute__((constructor))
static void initializeAppKitShimsEarly() {
    EnsureAppKitRuntimeShimsRegistered();
}

@interface DesktopPluginHostUIView : UIView
@property (nonatomic, strong) ShimNSView* rootNSView;
@property (nonatomic, strong) ShimNSWindow* shimWindow;
@end

@implementation DesktopPluginHostUIView
- (instancetype)initWithFrame:(CGRect)frame {
    if (self = [super initWithFrame:frame]) {
        self.multipleTouchEnabled = YES;
        self.userInteractionEnabled = YES;
        self.backgroundColor = [UIColor colorWithWhite:0.1 alpha:1.0];

        _shimWindow = [[ShimNSWindow alloc] init];
        _shimWindow.backingView = self;

        _rootNSView = [[ShimNSView alloc] initWithFrame:self.bounds];
        _rootNSView.shimWindow = _shimWindow;
        _rootNSView.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
        [self addSubview:_rootNSView];

        UIHoverGestureRecognizer* hover = [[UIHoverGestureRecognizer alloc] initWithTarget:self action:@selector(handleHover:)];
        [self addGestureRecognizer:hover];

        UIPanGestureRecognizer* scroll = [[UIPanGestureRecognizer alloc] initWithTarget:self action:@selector(handleScroll:)];
        scroll.allowedScrollTypesMask = UIScrollTypeMaskAll;
        scroll.minimumNumberOfTouches = 2;
        [self addGestureRecognizer:scroll];
    }
    return self;
}

- (void)layoutSubviews {
    [super layoutSubviews];
    self.rootNSView.frame = self.bounds;
}

- (ShimNSEvent*)makeMouseEventAt:(CGPoint)pt type:(NSUInteger)type button:(NSInteger)btn clicks:(NSInteger)clicks {
    ShimNSEvent* ev = [[ShimNSEvent alloc] init];
    ev.type = type;
    ev.locationInWindow = pt;
    ev.buttonNumber = btn;
    ev.clickCount = clicks;
    ev.timestamp = CACurrentMediaTime();
    return ev;
}

- (void)handleHover:(UIHoverGestureRecognizer*)gr {
    CGPoint pt = [gr locationInView:self.rootNSView];
    [self.rootNSView dispatchEventSelector:NSSelectorFromString(@"mouseMoved:")
                                withEvent:[self makeMouseEventAt:pt type:5 button:0 clicks:0]];
}

- (void)handleScroll:(UIPanGestureRecognizer*)gr {
    CGPoint delta = [gr translationInView:self.rootNSView];
    [gr setTranslation:CGPointZero inView:self.rootNSView];
    ShimNSEvent* ev = [self makeMouseEventAt:[gr locationInView:self.rootNSView] type:22 button:0 clicks:0];
    ev.scrollingDeltaX = delta.x;
    ev.scrollingDeltaY = delta.y;
    ev.hasPreciseScrollingDeltas = YES;
    [self.rootNSView dispatchEventSelector:NSSelectorFromString(@"scrollWheel:") withEvent:ev];
}

- (void)touchesBegan:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event {
    [self becomeFirstResponder];
    UITouch* t = touches.anyObject;
    CGPoint pt = [t locationInView:self.rootNSView];
    BOOL right = (event.buttonMask & UIEventButtonMaskSecondary) != 0;
    SEL sel = right ? NSSelectorFromString(@"rightMouseDown:") : NSSelectorFromString(@"mouseDown:");
    [self.rootNSView dispatchEventSelector:sel withEvent:[self makeMouseEventAt:pt type:(right ? 3 : 1) button:(right ? 1 : 0) clicks:(NSInteger)t.tapCount]];
}

- (void)touchesMoved:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event {
    UITouch* t = touches.anyObject;
    CGPoint pt = [t locationInView:self.rootNSView];
    BOOL right = (event.buttonMask & UIEventButtonMaskSecondary) != 0;
    SEL sel = right ? NSSelectorFromString(@"rightMouseDragged:") : NSSelectorFromString(@"mouseDragged:");
    [self.rootNSView dispatchEventSelector:sel withEvent:[self makeMouseEventAt:pt type:(right ? 7 : 6) button:(right ? 1 : 0) clicks:1]];
}

- (void)touchesEnded:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event {
    UITouch* t = touches.anyObject;
    CGPoint pt = [t locationInView:self.rootNSView];
    BOOL right = (event.buttonMask & UIEventButtonMaskSecondary) != 0;
    SEL sel = right ? NSSelectorFromString(@"rightMouseUp:") : NSSelectorFromString(@"mouseUp:");
    [self.rootNSView dispatchEventSelector:sel withEvent:[self makeMouseEventAt:pt type:(right ? 4 : 2) button:(right ? 1 : 0) clicks:1]];
}
@end

extern "C" void* CreateDesktopPluginHostView(CGRect frame, void** outNSViewPtr) {
    EnsureAppKitRuntimeShimsRegistered();
    DesktopPluginHostUIView* host = [[DesktopPluginHostUIView alloc] initWithFrame:frame];
    if (outNSViewPtr)
        *outNSViewPtr = (__bridge void*)host.rootNSView;
    return (__bridge_retained void*)host;
}

extern "C" void DestroyDesktopPluginHostView(void* hostView) {
    if (hostView) {
        DesktopPluginHostUIView* view = (__bridge_transfer DesktopPluginHostUIView*)hostView;
        [view removeFromSuperview];
    }
}

// App-Extension-Safe Document Picker (Works in BOTH Standalone AND AUv3 .appex!)
@interface ZipPickerDelegate : NSObject <UIDocumentPickerDelegate>
@property (nonatomic, assign) ZipPickerCallback callback;
@property (nonatomic, assign) void* userData;
@end

static ZipPickerDelegate* gActiveZipPickerDelegate = nil;

@implementation ZipPickerDelegate
- (void)documentPicker:(UIDocumentPickerViewController*)controller didPickDocumentsAtURLs:(NSArray<NSURL*>*)urls {
    NSURL* picked = urls.firstObject;
    if (picked && self.callback) {
        self.callback(picked.path.UTF8String, self.userData);
    }
    gActiveZipPickerDelegate = nil;
}

- (void)documentPickerWasCancelled:(UIDocumentPickerViewController*)controller {
    if (self.callback) {
        self.callback(nullptr, self.userData);
    }
    gActiveZipPickerDelegate = nil;
}
@end

extern "C" void PresentiOSZipDocumentPicker(void* nativeViewHandle, ZipPickerCallback callback, void* userData) {
    dispatch_async(dispatch_get_main_queue(), ^{
        UIView* anchorView = (__bridge UIView*)nativeViewHandle;
        UIViewController* presenter = nil;

        // Walk UIResponder chain (100% App-Extension-safe; avoids [UIApplication sharedApplication])
        UIResponder* responder = anchorView;
        while (responder != nil) {
            if ([responder isKindOfClass:[UIViewController class]]) {
                presenter = (UIViewController*)responder;
                break;
            }
            responder = [responder nextResponder];
        }

        if (presenter == nil) {
            if (callback) callback(nullptr, userData);
            return;
        }

        while (presenter.presentedViewController != nil) {
            presenter = presenter.presentedViewController;
        }

        ZipPickerDelegate* delegate = [[ZipPickerDelegate alloc] init];
        delegate.callback = callback;
        delegate.userData = userData;
        gActiveZipPickerDelegate = delegate;

        // Let any file be tapped (the editor checks it is a real ZIP).
        // asCopy:YES copies it into the container's tmp directory with full read access
        UIDocumentPickerViewController* picker = [[UIDocumentPickerViewController alloc]
            initForOpeningContentTypes:@[UTTypeData] asCopy:YES];
        picker.delegate = delegate;
        picker.allowsMultipleSelection = NO;
        picker.modalPresentationStyle = UIModalPresentationFormSheet;

        if (picker.popoverPresentationController != nil && anchorView != nil) {
            picker.popoverPresentationController.sourceView = anchorView;
            picker.popoverPresentationController.sourceRect = CGRectMake(
                CGRectGetMidX(anchorView.bounds), CGRectGetMinY(anchorView.bounds) + 44.0, 1.0, 1.0);
        }

        [presenter presentViewController:picker animated:YES completion:nil];
    });
}
