// The messages screens' scroll torture test (msga --debug-scroll N):
// every conversation in turn, then a thread with the panel open (both lists),
// then the same in the other theme — each scrolled through with
// ui::debug::scrollTour while Window::setVerify checks every frame. Prints a
// line per stage and a summary (verified frames, mismatches, frame times).
#pragma once

#include "app/screens/messages/context_fwd.h"

#include "prim/fn.h"

namespace screens {

struct DebugScrollHooks {
    prim::Fn<void(ConvRef)>     open;       // the shell's open(conv)
    prim::Fn<void(ConvRef, Ts)> openThread; // … openThread
    prim::Fn<void()>            closeThread;
};

// `done` gets the number of mismatching frames (0 = clean).
void debugScrollTour(
    Context                       &ctx,
    ui::Window                    &w,
    DebugScrollHooks               hooks,
    int                            eventsPerStage,
    prim::Fn<void(int mismatches)> done
);

} // namespace screens
