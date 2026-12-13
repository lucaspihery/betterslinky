#pragma once

#include "events/events.hpp"
#include "events/module.hpp"
#include "minecraft/mc_wrappers.hpp"

namespace slinky::modules {

events::Module* get_bed_tracker_module() noexcept;

// The bed Bed Tracker found for the current world; false when it has none.
bool bed_tracker_get_bed(events::GameContext* ctx, minecraft::Vec3i* out_bed) noexcept;

// Closest bed block in the cube of side 2 * radius + 1 centred on `center`.
bool find_nearest_bed(events::GameContext* ctx, const minecraft::Vec3i& center, int radius,
                      minecraft::Vec3i* out_bed) noexcept;

} // namespace slinky::modules
