#pragma once

#include "gfx/text_atlas.hpp"

#include <string>

namespace pixelvr {

// Width of `s` on the UI panel (metres) at a text size (a uitok::kText* height) and a Text Size
// (1.20 = 120%), in the face the renderer draws that size with (small sizes: the bold atlas when
// it is there). The renderer's settings measure and the headless test (tools/ui_color_test.cpp)
// both use it, so they agree on what fits. Defined in gfx/vulkan_renderer.cpp.
float uiTextWidth(const FontAtlas& regular, const FontAtlas* bold, float sizeM, float textScale, const std::string& s);

}  // namespace pixelvr
