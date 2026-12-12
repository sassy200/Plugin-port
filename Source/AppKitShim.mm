#import "AppKitShim.h"
#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>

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
@end

@implementation ShimNSEvent
- (CGFloat)deltaX { return self.scrollingDeltaX; }
- (CGFloat)deltaY { return self.scrollingDeltaY; }
@end

@interface ShimNSWindow : NSObject
@property (nonatomic, assign) UIView* backingView;
@property (nonatomic, retain) id firstResponder;
@end

@implementation ShimNSWindow
- (CGRect)frame {
    return self.backingView ? [self.backingView convertRect:self.backingView.bounds toView:nil] : CGRectZero;
}
- (CGFloat)backingScaleFactor { return [UIScreen mainScreen].scale; }
- (BOOL)makeFirstResponder:(id)responder { self.firstResponder = responder; return YES; }
- (CGPoint)mouseLocationOutsideOfEventStream { return CGPointZero; }
- (void)dealloc { [_firstResponder release]; [super dealloc]; }
@end

@interface ShimNSView : NSObject
@property (nonatomic, retain) UIView* uiView;
@property (nonatomic, assign) ShimNSWindow* window;
@property (nonatomic, assign) ShimNSView* superview;
@property (nonatomic, retain) NSMutableArray<ShimNSView*>* subviews;
@property (nonatomic, assign) CGRect frame;
@property (nonatomic, assign) BOOL hidden;
@property (nonatomic, assign) BOOL wantsLayer;
@property (nonatomic, retain) CALayer* layer;
@end

@implementation ShimNSView
- (instancetype)initWithFrame:(CGRect)frameRect {
    if (self = [super init]) {
        _frame = frameRect;
        _subviews = [[NSMutableArray alloc] init];
        _uiView = [[UIView alloc] initWithFrame:frameRect];
        _uiView.backgroundColor = [UIColor clearColor];
        _uiView.clipsToBounds = YES;
        _layer = [_uiView.layer retain];
        _wantsLayer = YES;
    }
    return self;
}
- (void)dealloc {
    [_uiView release];
    [_subviews release];
    [_layer release];
    [super dealloc];
}
- (CGRect)bounds { return CGRectMake(0, 0, self.frame.size.width, self.frame.size.height); }
- (void)setFrame:(CGRect)frame { _frame = frame; self.uiView.frame = frame; }
- (void)setFrameSize:(CGSize)newSize { CGRect f = self.frame; f.size = newSize; self.frame = f; }
- (void)setFrameOrigin:(CGPoint)newOrigin { CGRect f = self.frame; f.origin = newOrigin; self.frame = f; }
- (void)addSubview:(ShimNSView*)view {
    if (!view) return;
    view.superview = self;
    view.window = self.window;
    [self.subviews addObject:view];
    [self.uiView addSubview:view.uiView];
    if ([view respondsToSelector:@selector(viewDidMoveToWindow)])
        [view performSelector:@selector(viewDidMoveToWindow)];
}
- (void)removeFromSuperview {
    [self.uiView removeFromSuperview];
    [self.superview.subviews removeObject:self];
    self.superview = nil;
}
- (void)setNeedsDisplay:(BOOL)flag {
    if (flag) { [self.uiView setNeedsDisplay]; [self.layer setNeedsDisplay]; }
}
- (void)setNeedsDisplayInRect:(CGRect)invalidRect {
    [self.uiView setNeedsDisplayInRect:invalidRect];
    [self.layer setNeedsDisplayInRect:invalidRect];
}
- (CGPoint)convertPoint:(CGPoint)point fromView:(ShimNSView*)view {
    return [self.uiView convertPoint:point fromView:(view ? view.uiView : nil)];
}
- (CGPoint)convertPoint:(CGPoint)point toView:(ShimNSView*)view {
    return [self.uiView convertPoint:point toView:(view ? view.uiView : nil)];
}
- (BOOL)isFlipped { return YES; }
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)becomeFirstResponder { return YES; }
- (BOOL)resignFirstResponder { return YES; }
- (void)dispatchEventSelector:(SEL)sel withEvent:(ShimNSEvent*)event {
    ShimNSView* target = (self.subviews.lastObject != nil) ? self.subviews.lastObject : self;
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
    });
}

@interface DesktopPluginHostUIView : UIView
@property (nonatomic, retain) ShimNSView* rootNSView;
@property (nonatomic, retain) ShimNSWindow* shimWindow;
@end

@implementation DesktopPluginHostUIView

- (instancetype)initWithFrame:(CGRect)frame {
    if (self = [super initWithFrame:frame]) {
        self.multipleTouchEnabled = YES;
        self.userInteractionEnabled = YES;
        _shimWindow = [[ShimNSWindow alloc] init];
        _shimWindow.backingView = self;
        _rootNSView = [[ShimNSView alloc] initWithFrame:CGRectMake(0, 0, frame.size.width, frame.size.height)];
        _rootNSView.window = _shimWindow;
        [self addSubview:_rootNSView.uiView];

        UIHoverGestureRecognizer* hover = [[[UIHoverGestureRecognizer alloc] initWithTarget:self action:@selector(handleHover:)] autorelease];
        [self addGestureRecognizer:hover];

        UIPanGestureRecognizer* scroll = [[[UIPanGestureRecognizer alloc] initWithTarget:self action:@selector(handleScroll:)] autorelease];
        scroll.allowedScrollTypesMask = UIScrollTypeMaskAll;
        scroll.minimumNumberOfTouches = 2;
        [self addGestureRecognizer:scroll];
    }
    return self;
}

- (void)dealloc {
    [_rootNSView release];
    [_shimWindow release];
    [super dealloc];
}

- (void)layoutSubviews {
    [super layoutSubviews];
    self.rootNSView.frame = self.bounds;
    for (ShimNSView* child in self.rootNSView.subviews)
        child.frame = self.bounds;
}

- (BOOL)canBecomeFirstResponder { return YES; }

- (ShimNSEvent*)makeMouseEventAt:(CGPoint)pt type:(NSUInteger)type button:(NSInteger)btn clicks:(NSInteger)clicks {
    ShimNSEvent* ev = [[[ShimNSEvent alloc] init] autorelease];
    ev.type = type;
    ev.locationInWindow = pt;
    ev.buttonNumber = btn;
    ev.clickCount = clicks;
    ev.timestamp = CACurrentMediaTime();
    return ev;
}

- (void)handleHover:(UIHoverGestureRecognizer*)gr {
    CGPoint pt = [gr locationInView:self];
    [self.rootNSView dispatchEventSelector:NSSelectorFromString(@"mouseMoved:") withEvent:[self makeMouseEventAt:pt type:5 button:0 clicks:0]];
}

- (void)handleScroll:(UIPanGestureRecognizer*)gr {
    CGPoint delta = [gr translationInView:self];
    [gr setTranslation:CGPointZero inView:self];
    ShimNSEvent* ev = [self makeMouseEventAt:[gr locationInView:self] type:22 button:0 clicks:0];
    ev.scrollingDeltaX = delta.x;
    ev.scrollingDeltaY = delta.y;
    ev.hasPreciseScrollingDeltas = YES;
    [self.rootNSView dispatchEventSelector:NSSelectorFromString(@"scrollWheel:") withEvent:ev];
}

- (void)touchesBegan:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event {
    [self becomeFirstResponder];
    UITouch* t = touches.anyObject;
    CGPoint pt = [t locationInView:self];
    BOOL right = (event.buttonMask & UIEventButtonMaskSecondary) != 0;
    SEL sel = right ? NSSelectorFromString(@"rightMouseDown:") : NSSelectorFromString(@"mouseDown:");
    [self.rootNSView dispatchEventSelector:sel withEvent:[self makeMouseEventAt:pt type:(right ? 3 : 1) button:(right ? 1 : 0) clicks:(NSInteger)t.tapCount]];
}

- (void)touchesMoved:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event {
    UITouch* t = touches.anyObject;
    CGPoint pt = [t locationInView:self];
    BOOL right = (event.buttonMask & UIEventButtonMaskSecondary) != 0;
    SEL sel = right ? NSSelectorFromString(@"rightMouseDragged:") : NSSelectorFromString(@"mouseDragged:");
    [self.rootNSView dispatchEventSelector:sel withEvent:[self makeMouseEventAt:pt type:(right ? 7 : 6) button:(right ? 1 : 0) clicks:1]];
}

- (void)touchesEnded:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event {
    UITouch* t = touches.anyObject;
    CGPoint pt = [t locationInView:self];
    BOOL right = (event.buttonMask & UIEventButtonMaskSecondary) != 0;
    SEL sel = right ? NSSelectorFromString(@"rightMouseUp:") : NSSelectorFromString(@"mouseUp:");
    [self.rootNSView dispatchEventSelector:sel withEvent:[self makeMouseEventAt:pt type:(right ? 4 : 2) button:(right ? 1 : 0) clicks:1]];
}

- (void)pressesBegan:(NSSet<UIPress*>*)presses withEvent:(UIPressesEvent*)event {
    for (UIPress* press in presses) {
        if (press.key) {
            ShimNSEvent* ev = [[[ShimNSEvent alloc] init] autorelease];
            ev.type = 10;
            ev.characters = press.key.characters;
            ev.charactersIgnoringModifiers = press.key.charactersIgnoringModifiers;
            ev.keyCode = (unsigned short)press.key.keyCode;
            ev.timestamp = CACurrentMediaTime();
            [self.rootNSView dispatchEventSelector:NSSelectorFromString(@"keyDown:") withEvent:ev];
        }
    }
}

- (void)pressesEnded:(NSSet<UIPress*>*)presses withEvent:(UIPressesEvent*)event {
    for (UIPress* press in presses) {
        if (press.key) {
            ShimNSEvent* ev = [[[ShimNSEvent alloc] init] autorelease];
            ev.type = 11;
            ev.characters = press.key.characters;
            ev.charactersIgnoringModifiers = press.key.charactersIgnoringModifiers;
            ev.keyCode = (unsigned short)press.key.keyCode;
            ev.timestamp = CACurrentMediaTime();
            [self.rootNSView dispatchEventSelector:NSSelectorFromString(@"keyUp:") withEvent:ev];
        }
    }
}

@end

extern "C" void* CreateDesktopPluginHostView(CGRect frame, void** outNSViewPtr) {
    EnsureAppKitRuntimeShimsRegistered();
    DesktopPluginHostUIView* host = [[DesktopPluginHostUIView alloc] initWithFrame:frame];
    if (outNSViewPtr)
        *outNSViewPtr = (void*)host.rootNSView;
    return (void*)host;
}

extern "C" void DestroyDesktopPluginHostView(void* hostView) {
    if (hostView) {
        UIView* view = (UIView*)hostView;
        [view removeFromSuperview];
        [view release];
    }
}
