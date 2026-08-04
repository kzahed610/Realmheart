#pragma once

#include "animation/layered/FlowWarp.hpp"

#include <string>

namespace realmheart::animation::character {

using Argb32ImageView = layered::Argb32ImageView;

// Produces premultiplied Cairo ARGB32 pixels. The flow map stores encoded
// direction in R/G and the movement mask controls local strength. Sampling is
// inverse-mapped with bilinear filtering so transparent boundaries remain
// stable and the source never develops unfilled holes.
[[nodiscard]] std::optional<std::vector<std::uint8_t>> warp_hair_argb32(
    Argb32ImageView source,
    Argb32ImageView flow,
    Argb32ImageView movement_mask,
    double displacement_pixels,
    std::string* error_message = nullptr
);

} // namespace realmheart::animation::character
