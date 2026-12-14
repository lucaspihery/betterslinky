#pragma once

#include <cstddef>
#include "events/module.hpp"

namespace slinky::modules {

inline constexpr size_t kModuleRegistryCount = 71;

// Returns the 71-element module registry in alphabetical order
events::Module* const* get_module_registry() noexcept;

} // namespace slinky::modules
