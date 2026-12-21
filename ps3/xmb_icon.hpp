#pragma once

// The XMB icon (ICON0.PNG of the installed package) made from the title screen's logo on the user's disc.
namespace ps3::icon {

// Once a frame: writes the icon the first time the title screen's model is loaded, unless the icon is already one.
void frame();
// Writes it now (force: even if there is one already). False while the title model is not loaded.
bool make(bool force);
// Lab: the logo textures and the composed icon as PNGs in the screenshots folder.
void dumpTitleTextures();

} // namespace ps3::icon
