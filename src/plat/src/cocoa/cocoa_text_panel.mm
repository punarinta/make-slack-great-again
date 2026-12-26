// The system's own panels for a piece of text: the dictionary's (Look Up) and
// the translation's.
//
// Look Up is public API. Translation has only a SwiftUI one, so its panel is
// opened the way a text view does it: an unseen NSTextView holding the text is
// asked for its context menu, whose "Translate" item is then performed. The
// one private thing about it is the class name the item is known by. Where a
// macOS has no such item, translating is reported as unsupported.
#include "cocoa/cocoa_internal.h"

// Never hit, focused or read out: only there for AppKit to ask and to anchor
// the panel to.
@interface PlatUnseenText : NSTextView
@end

@implementation PlatUnseenText
- (NSView *)hitTest:(NSPoint)point {
    return nil;
}
- (BOOL)acceptsFirstResponder {
    return NO;
}
- (BOOL)isAccessibilityElement {
    return NO;
}
@end

namespace plat::cocoa {

namespace {

// Wide enough that the click lands on text; tiny, so that the panel points at
// the place asked for whatever the text's length.
constexpr double kSide = 16, kFontSize = 1;

PlatUnseenText *unseenText(NSString *text, NSPoint at) {
    const NSRect    r     = NSMakeRect(at.x - kSide / 2, at.y - kSide / 2, kSide, kSide);
    PlatUnseenText *v     = [[PlatUnseenText alloc] initWithFrame:r];
    v.editable            = NO;
    v.drawsBackground     = NO;
    v.alphaValue          = 0;
    v.verticallyResizable = NO;
    v.textContainerInset  = NSZeroSize;
    v.textContainer.lineFragmentPadding = 0;
    v.font                              = [NSFont systemFontOfSize:kFontSize];
    v.string                            = text;
    v.selectedRange                     = NSMakeRange(0, text.length);
    return v;
}

// `v`'s own "Translate" for a right click on its first (selected) character.
NSMenuItem *translateItem(PlatUnseenText *v) {
    const NSPoint first = NSMakePoint(0.5, 0.5); // a text view is flipped
    NSEvent      *click = [NSEvent mouseEventWithType:NSEventTypeRightMouseDown
                                             location:[v convertPoint:first toView:nil]
                                        modifierFlags:0
                                            timestamp:0
                                         windowNumber:v.window.windowNumber
                                              context:nil
                                          eventNumber:0
                                           clickCount:1
                                             pressure:1];
    for (NSMenuItem *i in [v menuForEvent:click].itemArray)
        if (i.action &&
            [NSStringFromClass([i.target class]) isEqualToString:@"RVTranslateMenuItem"])
            return i;
    return nil;
}

} // namespace

bool CocoaWindow::supportsTextPanel(TextPanel p) const {
    if (p == TextPanel::LookUp)
        return true;
    // Asked once: the first menu loads the frameworks behind it (~70 ms).
    static const bool translates = [&] {
        @try {
            PlatUnseenText *v = unseenText(@"a", NSZeroPoint);
            [view addSubview:v];
            const bool found = translateItem(v) != nil;
            [v removeFromSuperview];
            return found;
        } @catch (NSException *) {
            return false;
        }
    }();
    return translates;
}

bool CocoaWindow::showTextPanel(TextPanel p, std::string_view utf8, Point at) {
    NSString *text = [[NSString alloc] initWithBytes:utf8.data()
                                              length:utf8.size()
                                            encoding:NSUTF8StringEncoding];
    if (!text.length)
        return false;
    @autoreleasepool {
        @try {
            const NSPoint pt = NSMakePoint(at.x, at.y); // PlatView is flipped too
            if (p == TextPanel::LookUp) {
                NSDictionary *attrs = @{NSFontAttributeName : [NSFont systemFontOfSize:kFontSize]};
                [view showDefinitionForAttributedString:[[NSAttributedString alloc]
                                                            initWithString:text
                                                                attributes:attrs]
                                                atPoint:pt];
                return true;
            }
            // The panel is anchored to it: it stays until the next one.
            [_unseenText removeFromSuperview];
            PlatUnseenText *v = unseenText(text, pt);
            _unseenText       = v;
            [view addSubview:v];
            NSMenuItem *item = translateItem(v);
            return item && [NSApp sendAction:item.action to:item.target from:item];
        } @catch (NSException *e) {
            std::fprintf(stderr, "plat/cocoa: no text panel (%s)\n", e.reason.UTF8String);
            return false;
        }
    }
}

} // namespace plat::cocoa
