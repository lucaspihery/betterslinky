#pragma once

#include <cstddef>
#include "events/module.hpp"

namespace slinky::modules {

inline constexpr size_t kModuleRegistryCount = 73;

// Returns the 72-element module registry in alphabetical order
events::Module* const* get_module_registry() noexcept;

} // namespace slinky::modules
