#pragma once

#include <string>
#include <vector>

namespace twb::browser {

// The names of what the Wayland server at this socket offers; empty if none answers.
std::vector<std::string> waylandInterfaces(const std::string& socketPath);

enum class Display { Wayland, X11 };
// Wayland if it is there, as every X11 client can read the keyboard and act on all
// windows. But some Wayland servers, such as GNOME's, leave drawing the title bar to
// the program. TWB cannot do that yet, so X11 is better there, if there is any.
// SDL_VIDEO_DRIVER overrides all this.
Display chooseDisplay();

// Leaves only what belongs to that one in the environment, and so in the sandbox.
void useDisplay(Display display);
void useNoDisplay();

}  // namespace twb::browser
