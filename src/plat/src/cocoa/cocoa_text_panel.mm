// The system's own panels for a piece of text: the dictionary's (Look Up) and
// the translation's.
//
// Look Up is public API. The translation's is public only in SwiftUI, so its
// view controller is taken from the private framework behind that, as WebKit
// does for web pages (WebViewImpl::handleContextMenuTranslation). It is looked
// up at run time: where a macOS has it no more, or not with what is used here,
// translating is reported as unsupported.
#include "cocoa/cocoa_internal.h"

#include <dlfcn.h>

// What is used of LTUITranslationViewController.
@protocol PlatTranslationPanel
@property(class, nonatomic, readonly) BOOL     isAvailable;
@property(nonatomic, copy) NSAttributedString *text;
@property(nonatomic) BOOL                      isSourceEditable;
@property(nonatomic, copy) void (^replacementHandler)(NSAttributedString *);
@end

namespace plat::cocoa {

namespace {

// The view controller's class; nil: not to be had.
Class translationPanel() {
    static Class const cls = [] {
        dlopen(
            "/System/Library/PrivateFrameworks/TranslationUIServices.framework/"
            "TranslationUIServices",
            RTLD_LAZY
        );
        Class c = NSClassFromString(@"LTUITranslationViewController");
        return [c isSubclassOfClass:[NSViewController class]] &&
                       [c respondsToSelector:@selector(isAvailable)] &&
                       [c instancesRespondToSelector:@selector(setText:)] &&
                       [c instancesRespondToSelector:@selector(setIsSourceEditable:)] &&
                       [c instancesRespondToSelector:@selector(setReplacementHandler:)]
                   ? c
                   : Nil;
    }();
    return cls;
}

} // namespace

bool CocoaWindow::supportsTextPanel(TextPanel p) const {
    return p == TextPanel::LookUp || [(Class<PlatTranslationPanel>)translationPanel() isAvailable];
}

bool CocoaWindow::showTextPanel(
    TextPanel p, std::string_view utf8, Point at, prim::Fn<void(std::string)> onReplace
) {
    NSString *text = [[NSString alloc] initWithBytes:utf8.data()
                                              length:utf8.size()
                                            encoding:NSUTF8StringEncoding];
    if (!text.length || !supportsTextPanel(p))
        return false;
    @autoreleasepool {
        @try {
            const NSPoint pt = NSMakePoint(at.x, at.y); // PlatView is flipped too
            if (p == TextPanel::LookUp) {
                // Tiny: it only says where the panel points (the text itself
                // is ours to draw, see PlatNSWindow's addChildWindow:).
                NSDictionary *attrs = @{NSFontAttributeName : [NSFont systemFontOfSize:1]};
                [view showDefinitionForAttributedString:[[NSAttributedString alloc]
                                                            initWithString:text
                                                                attributes:attrs]
                                                atPoint:pt];
                return true;
            }
            NSViewController<PlatTranslationPanel> *panel = [[translationPanel() alloc] init];
            panel.text = [[NSAttributedString alloc] initWithString:text];
            if (onReplace) {
                auto fn = std::make_shared<prim::Fn<void(std::string)>>(std::move(onReplace));
                panel.isSourceEditable   = YES;
                panel.replacementHandler = ^(NSAttributedString *with) {
                  if (const char *s = with.string.UTF8String)
                      (*fn)(s);
                };
            }
            if (NSEqualSizes(panel.preferredContentSize, NSZeroSize))
                panel.preferredContentSize = NSMakeSize(400, 400);
            NSPopover *popover            = [NSPopover new]; // keeps itself while shown
            popover.behavior              = NSPopoverBehaviorTransient;
            popover.appearance            = view.effectiveAppearance;
            popover.contentViewController = panel;
            popover.contentSize           = panel.preferredContentSize;
            [popover showRelativeToRect:NSMakeRect(pt.x, pt.y, 1, 1)
                                 ofView:view
                          preferredEdge:NSRectEdgeMaxY];
            return popover.shown;
        } @catch (NSException *e) {
            std::fprintf(stderr, "plat/cocoa: no text panel (%s)\n", e.reason.UTF8String);
            return false;
        }
    }
}

} // namespace plat::cocoa
