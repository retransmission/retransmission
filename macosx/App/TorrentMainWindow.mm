// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "TorrentMainWindow.h"
#import "TorrentMainView.h"

static CGFloat const MinimumListWidth = 350;
static CGFloat const DefaultInspectorWidth = 350;
static CGFloat const MinimumInspectorWidth = 325;
static CGFloat const MaximumInspectorWidth = 600;
static CGFloat const OverlayMargin = 12;
static CGFloat const EnterOverlayWidth = 760;
static CGFloat const LeaveOverlayWidth = 820;

@interface InspectorResizeHandle : NSView
@property(nonatomic, weak) NSView* pane;
@property(nonatomic, copy) void (^resizePane)(CGFloat width);
@property(nonatomic) CGFloat dragStart;
@property(nonatomic) CGFloat initialWidth;
@end

@implementation InspectorResizeHandle

- (BOOL)mouseDownCanMoveWindow
{
    return NO;
}

- (void)resetCursorRects
{
    [self addCursorRect:self.bounds cursor:NSCursor.resizeLeftRightCursor];
}

- (void)mouseDown:(NSEvent*)event
{
    self.dragStart = event.locationInWindow.x;
    self.initialWidth = NSWidth(self.pane.frame);
}

- (void)mouseDragged:(NSEvent*)event
{
    CGFloat const width = self.initialWidth + self.dragStart - event.locationInWindow.x;
    self.resizePane(MAX(MinimumInspectorWidth, MIN(width, MaximumInspectorWidth)));
}

@end

@interface TorrentMainWindow ()

@property(nonatomic, readonly) NSViewController* listController;
@property(nonatomic, readonly) NSViewController* inspector;
@property(nonatomic, readonly) NSSplitViewItem* inspectorItem;
@property(nonatomic) NSVisualEffectView* overlay;
@property(nonatomic) NSLayoutConstraint* overlayTrailing;
@property(nonatomic) NSLayoutConstraint* overlayWidth;
@property(nonatomic) CGFloat preferredInspectorWidth;
@property(nonatomic, readonly) NSSplitView* splitView;
@property(nonatomic) InspectorResizeHandle* resizeHandle;
@property(nonatomic) BOOL changingPresentation;
@property(nonatomic) BOOL prefersOverlay;
@property(nonatomic) NSUInteger transitionID;

@end

@implementation TorrentMainWindow

- (instancetype)initWithMainView:(TorrentMainView*)mainView inspector:(NSViewController*)inspector
{
    self = [super initWithContentRect:NSMakeRect(71, 712, 480, 269)
                            styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable)
                              backing:NSBackingStoreBuffered
                                defer:NO];

    if (self) {
        self.title = @"Retransmission";
        self.contentMinSize = NSMakeSize(MinimumListWidth, 264);
        self.tabbingMode = NSWindowTabbingModeDisallowed;
        self.releasedWhenClosed = NO;
        self.restorable = NO;

        _listController = [[NSViewController alloc] init];
        _listController.view = mainView.listView;
        NSSplitViewItem* listItem = [NSSplitViewItem splitViewItemWithViewController:_listController];
        listItem.minimumThickness = MinimumListWidth;

        _inspector = inspector;
        _preferredInspectorWidth = DefaultInspectorWidth;
        NSViewController* pane = [[NSViewController alloc] init];
        pane.view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, DefaultInspectorWidth, 480)];
        // The toolbar spans both panes and has no separate inspector section.
        _inspectorItem = [NSSplitViewItem splitViewItemWithViewController:pane];
        _inspectorItem.holdingPriority = NSLayoutPriorityDefaultLow + 10;
        _inspectorItem.canCollapseFromWindowResize = NO;
        _inspectorItem.maximumThickness = MaximumInspectorWidth;
        _inspectorItem.minimumThickness = MinimumInspectorWidth;
        _inspectorItem.canCollapse = YES;
        _inspectorItem.collapseBehavior = NSSplitViewItemCollapseBehaviorPreferResizingSiblingsWithFixedSplitView;
        _inspectorItem.collapsed = YES;

        NSSplitViewController* split = [[NSSplitViewController alloc] init];
        _splitView = split.splitView;
        split.splitView.vertical = YES;
        split.splitView.dividerStyle = NSSplitViewDividerStyleThin;
        [split addSplitViewItem:listItem];
        [split addSplitViewItem:_inspectorItem];
        NSViewController* root = [[NSViewController alloc] init];
        mainView.frame = self.contentView.bounds;
        root.view = mainView;
        [root addChildViewController:split];
        [mainView installSplitView:split.view];
        self.contentViewController = root;
        self.frameAutosaveName = @"TransmissionWindow";

        [_inspectorItem addObserver:self forKeyPath:@"collapsed" options:0 context:nullptr];
        [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(windowResized:)
                                                   name:NSWindowDidResizeNotification
                                                 object:self];
        _prefersOverlay = NSWidth(self.contentView.bounds) < LeaveOverlayWidth;
        self.inspectorVisible = [NSUserDefaults.standardUserDefaults boolForKey:@"InfoVisible"];
    }
    return self;
}

- (void)setInspectorVisible:(BOOL)visible
{
    if (_inspectorVisible == visible) {
        return;
    }
    _inspectorVisible = visible;
    BOOL const animate = self.visible && !self.inLiveResize && !NSWorkspace.sharedWorkspace.accessibilityDisplayShouldReduceMotion;
    [self updateInspectorPresentationAnimated:animate];
}

- (void)windowResized:(NSNotification*)notification
{
    CGFloat const width = NSWidth(self.contentView.bounds);
    if (width < EnterOverlayWidth) {
        self.prefersOverlay = YES;
    } else if (width > LeaveOverlayWidth) {
        self.prefersOverlay = NO;
    }
    if (self.inspectorVisible) {
        [self updateInspectorPresentationAnimated:NO];
    }
}

- (void)observeValueForKeyPath:(NSString*)keyPath ofObject:(id)object change:(NSDictionary*)change context:(void*)context
{
    if (object != self.inspectorItem) {
        [super observeValueForKeyPath:keyPath ofObject:object change:change context:context];
        return;
    }

    // Dragging the divider can show or hide the inspector independently of the toolbar.
    if (!self.changingPresentation) {
        self.inspectorVisible = !self.inspectorItem.collapsed;
    }
}

- (void)detachInspector
{
    if (self.inspector.parentViewController) {
        [self.inspector.view removeFromSuperview];
        [self.inspector removeFromParentViewController];
    }
    self.overlayWidth = nil;
    [self.resizeHandle removeFromSuperview];
    [self.overlay removeFromSuperview];
    self.resizeHandle = nil;
    self.overlay = nil;
    self.overlayTrailing = nil;
}

- (void)updateInspectorPresentationAnimated:(BOOL)animate
{
    if (self.changingPresentation) {
        return;
    }

    CGFloat const width = NSWidth(self.contentView.bounds);
    NSViewController* pane = self.inspectorItem.viewController;
    CGFloat const paneWidth = self.preferredInspectorWidth;
    // A wide overlay must not raise the window's minimum content width.
    CGFloat const overlayWidth = MIN(paneWidth, width - OverlayMargin);
    BOOL const needsOverlay = self.prefersOverlay || width < paneWidth + MinimumListWidth + self.splitView.dividerThickness;
    BOOL const overlay = self.inspectorVisible ? needsOverlay : self.overlay != nil;
    NSViewController* parent = overlay ? self.listController : pane;
    self.overlayWidth.constant = overlayWidth;
    if (self.inspectorVisible && self.inspector.parentViewController == parent && !animate) {
        return;
    }

    self.changingPresentation = YES;
    NSUInteger const transition = ++self.transitionID;
    if (self.inspectorVisible && self.inspector.parentViewController != parent) {
        [self detachInspector];
        if (overlay) {
            self.inspectorItem.collapsed = YES;
        }
        [parent addChildViewController:self.inspector];
        NSView* container = overlay ? [self addOverlayWithWidth:overlayWidth] : pane.view;
        NSView* view = self.inspector.view;
        view.frame = container.bounds;
        view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        [container addSubview:view];
        if (!overlay) {
            [self installHandleForContainer:self.splitView splitView:self.splitView];
        }
        if (overlay && animate) {
            self.overlayTrailing.constant = overlayWidth;
            [self.contentView layoutSubtreeIfNeeded];
        }
    }

    BOOL const hidden = !self.inspectorVisible;
    CGFloat const offset = hidden ? NSWidth(self.overlay.frame) : 0;
    if (animate) {
        [NSAnimationContext runAnimationGroup:^(NSAnimationContext* context) {
            context.duration = 0.2;
            if (overlay) {
                self.overlayTrailing.animator.constant = offset;
            } else {
                self.inspectorItem.animator.collapsed = hidden;
            }
        } completionHandler:^{
            // A second toggle or a resize can supersede an outgoing animation.
            if (hidden && self.transitionID == transition) {
                [self detachInspector];
            }
        }];
    } else {
        self.inspectorItem.collapsed = hidden || overlay;
        self.overlayTrailing.constant = offset;
        if (hidden) {
            [self detachInspector];
        }
    }
    if (!hidden && !overlay && (!animate || NSWidth(pane.view.frame) != paneWidth)) {
        [self.contentView layoutSubtreeIfNeeded];
        [self positionDividerForWidth:paneWidth];
    }
    self.changingPresentation = NO;
}

- (NSView*)addOverlayWithWidth:(CGFloat)width
{
    NSView* list = self.listController.view;
    NSVisualEffectView* overlay = [[NSVisualEffectView alloc] initWithFrame:list.bounds];
    overlay.translatesAutoresizingMaskIntoConstraints = NO;
    overlay.material = NSVisualEffectMaterialPopover;
    overlay.blendingMode = NSVisualEffectBlendingModeWithinWindow;
    overlay.wantsLayer = YES;
    NSShadow* shadow = [[NSShadow alloc] init];
    shadow.shadowBlurRadius = 10;
    shadow.shadowOffset = NSMakeSize(-2, 0);
    shadow.shadowColor = [NSColor.blackColor colorWithAlphaComponent:0.3];
    overlay.shadow = shadow;
    [list addSubview:overlay];

    self.overlayTrailing = [overlay.trailingAnchor constraintEqualToAnchor:list.trailingAnchor];
    NSLayoutConstraint* preferredWidth = [overlay.widthAnchor constraintEqualToConstant:width];
    preferredWidth.priority = NSLayoutPriorityDefaultHigh;
    [NSLayoutConstraint activateConstraints:@[
        [overlay.topAnchor constraintEqualToAnchor:list.topAnchor],
        [overlay.bottomAnchor constraintEqualToAnchor:list.bottomAnchor],
        self.overlayTrailing,
        preferredWidth,
    ]];
    self.overlay = overlay;
    [self installHandleForContainer:overlay splitView:nil];
    self.overlayWidth = preferredWidth;
    return overlay;
}

- (void)positionDividerForWidth:(CGFloat)width
{
    CGFloat const position = NSWidth(self.splitView.bounds) - self.splitView.dividerThickness - width;
    [self.splitView setPosition:position ofDividerAtIndex:0];
}

- (void)installHandleForContainer:(NSView*)container splitView:(NSSplitView*)split
{
    NSView* host = split ? split.superview : container.superview;
    NSLayoutXAxisAnchor* edge = split ? self.listController.view.rightAnchor : container.leftAnchor;
    self.resizeHandle = [[InspectorResizeHandle alloc] init];
    self.resizeHandle.translatesAutoresizingMaskIntoConstraints = NO;
    self.resizeHandle.pane = split ? self.inspectorItem.viewController.view : container;
    __weak TorrentMainWindow* weakWindow = self;
    self.resizeHandle.resizePane = ^(CGFloat width) {
        TorrentMainWindow* window = weakWindow;
        CGFloat const available = NSWidth(window.splitView.bounds);
        if (window.overlay) {
            width = MIN(width, available - OverlayMargin);
            window.overlayWidth.constant = width;
        } else {
            width = MIN(width, available - MinimumListWidth - window.splitView.dividerThickness);
            [window positionDividerForWidth:width];
        }
        window.preferredInspectorWidth = width;
    };
    [host addSubview:self.resizeHandle];
    [NSLayoutConstraint activateConstraints:@[
        [self.resizeHandle.centerXAnchor constraintEqualToAnchor:edge],
        [self.resizeHandle.widthAnchor constraintEqualToConstant:12],
        [self.resizeHandle.topAnchor constraintEqualToAnchor:container.topAnchor],
        [self.resizeHandle.bottomAnchor constraintEqualToAnchor:container.bottomAnchor],
    ]];
}

- (void)sendEvent:(NSEvent*)event
{
    if (self.overlay) {
        if (event.type == NSEventTypeKeyDown && [event.charactersIgnoringModifiers isEqualToString:@"\e"] &&
            ![self.firstResponder isKindOfClass:NSTextView.class]) {
            self.inspectorVisible = NO;
            return;
        }
        if (event.type == NSEventTypeLeftMouseDown) {
            NSView* list = self.listController.view;
            NSPoint const point = [list convertPoint:event.locationInWindow fromView:nil];
            // AppKit starts window resizing from mouse downs just inside the window edge.
            NSRect const clickArea = NSInsetRect(list.bounds, 8, 0);
            if (NSPointInRect(point, clickArea) && !NSPointInRect(point, self.overlay.frame) &&
                !NSPointInRect(point, self.resizeHandle.frame)) {
                self.inspectorVisible = NO;
            }
        }
    }
    [super sendEvent:event];
}

@end
