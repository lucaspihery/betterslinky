#pragma once
#include "events/module.hpp"

namespace slinky::modules {
events::Module* get_bridge_assist_module() noexcept;
// True while Bridge Assist's own fast place handles the held right click (Fast Place then stays out).
bool bridge_assist_is_fast_placing() noexcept;
} // namespace slinky::modules
