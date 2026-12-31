// Which interface is built in: the desktop one (default) or the phone one
// (-DMSGA_MOBILE=ON). A compile-time constant, so `if constexpr (ui::kMobile)`
// leaves nothing of the other one in the binary; whole pieces that exist only
// on phones are files of their own, added to the build with the option
// (screens/shell/shell_mobile.cpp).
#pragma once

namespace ui {

#ifdef MSGA_MOBILE
inline constexpr bool kMobile = true;
#else
inline constexpr bool kMobile = false;
#endif

} // namespace ui
