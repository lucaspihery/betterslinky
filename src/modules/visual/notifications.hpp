#pragma once
#include "events/module.hpp"

namespace slinky::modules {
events::Module* get_notifications_module() noexcept;

enum class NotificationKind { Info, Success, Error, Alert };

// Shows a toast with plain text (no § formatting codes). Returns false, and shows nothing, when
// toasts would not be seen right now (Notifications disabled, or hidden while in game), so that
// the caller can fall back to the chat. Safe to call from any thread.
bool post_notification(NotificationKind kind, const char* text) noexcept;
} // namespace slinky::modules
