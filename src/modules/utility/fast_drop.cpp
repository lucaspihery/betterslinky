#include "modules/utility/fast_drop.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "config/settings.hpp"
#include "events/events.hpp"
#include "gui/widgets.hpp"
#include "minecraft/game_helpers.hpp"
#include "minecraft/item_database.hpp"
#include "minecraft/mc_wrappers.hpp"
#include "util/containers.hpp"

namespace slinky::modules {

namespace {

// Bedwars resources.
constexpr int32_t kItemDiamond = 264;
constexpr int32_t kItemIronIngot = 265;
constexpr int32_t kItemGoldIngot = 266;
constexpr int32_t kItemEmerald = 388;

// InventoryPlayer.mainInventory: 0..8 hotbar, 9..35 main.
constexpr int32_t kMainInventorySize = 36;
// ContainerPlayer (window 0) slot ids: 9..35 main inventory, 36..44 hotbar.
constexpr int32_t kHotbarContainerSlotBase = 36;
constexpr int32_t kPlayerWindowId = 0;
// ClickType THROW with button 1 drops the whole stack (Ctrl + Q in the inventory).
constexpr int32_t kClickModeThrow = 4;
constexpr int32_t kThrowWholeStackButton = 1;

void get_extra_item_picker_options(const char* const** out_items, size_t* out_count) noexcept {
    mc::get_all_item_names(out_items, out_count);
}

void on_game_tick(void* event) noexcept;
void on_client_shutdown(void* event) noexcept;
void render_settings(gui::ClickGui* gui, gui::GuiRenderer* renderer) noexcept;
void visit_config(config::ConfigArchive* archive) noexcept;

struct FastDropState {
    events::Module base{};

    // Runtime state
    util::PodVector<mc::ItemIdEntry> extra_items_list{};
    // Container slots already thrown during the current fall. A slot is clicked at most once per
    // fall, so a server that refuses the drop and resyncs the slot does not get spammed.
    uint64_t thrown_slots = 0;
    jmethodID mid_window_click = nullptr;
    bool window_click_resolved = false;

    // Settings
    config::FloatSetting trigger_y{{}, "Trigger Y", "Below Y %.0f", 1.0f, 0.0f, -64.0f, 64.0f, 0.0f, 0.0f};
    config::FloatSetting drops_per_tick{{}, "Drops per tick", "%.0f", 1.0f, 0.0f, 1.0f, 36.0f, 36.0f, 36.0f};
    config::BoolSetting iron{{}, "Iron", true, true, {}};
    config::BoolSetting gold{{}, "Gold", true, true, {}};
    config::BoolSetting diamond{{}, "Diamond", true, true, {}};
    config::BoolSetting emerald{{}, "Emerald", true, true, {}};
    config::BoolSetting all_items{{}, "All items", false, false, {}};
    config::DynamicListSetting extra_items{
        "Extra items",
        "Search item",
        mc::validate_item_name_input,
        config::DynamicListItemKind::StringOnly,
        0,
        nullptr,
        mc::item_filter_list_count,
        mc::item_filter_list_get_name,
        nullptr,
        mc::item_filter_list_add,
        mc::item_filter_list_remove,
        mc::item_filter_list_clear,
        get_extra_item_picker_options,
        false,
        {},
    };

    FastDropState() noexcept {
        extra_items.ctx = &extra_items_list;

        base.name = "Fast Drop";
        base.description = "Drops your resources when you fall into the void.";
        base.category = events::ModuleCategory::Utility;
        base.enabled = false;
        base.flags = events::kModuleFlagNone;
        base.keybind = 0;
        base.hold_mode = false;
        base.events[events::kEventGameTick] = {on_game_tick, 0, 0};
        base.events[events::kEventClientShutdown] = {on_client_shutdown, 0, 0};
        base.render_settings = render_settings;
        base.visit_config = visit_config;
    }
};

FastDropState g_fast_drop{};

// Fallback when the name lookup fails (unknown client remapping): finds the only
// PlayerControllerMP method shaped like windowClick(int, int, int, int, EntityPlayer) -> ItemStack.
jmethodID find_window_click_by_signature(JNIEnv* env, const mc::Mappings* m) noexcept {
    jclass class_cls = env->FindClass("java/lang/Class");
    jclass method_cls = env->FindClass("java/lang/reflect/Method");
    if (class_cls == nullptr || method_cls == nullptr) {
        env->ExceptionClear();
        return nullptr;
    }
    jmethodID get_methods = env->GetMethodID(class_cls, "getDeclaredMethods", "()[Ljava/lang/reflect/Method;");
    jmethodID get_params = env->GetMethodID(method_cls, "getParameterTypes", "()[Ljava/lang/Class;");
    jmethodID get_return = env->GetMethodID(method_cls, "getReturnType", "()Ljava/lang/Class;");
    if (get_methods == nullptr || get_params == nullptr || get_return == nullptr) {
        env->ExceptionClear();
        return nullptr;
    }
    auto methods = static_cast<jobjectArray>(env->CallObjectMethod(m->cls_player_controller_mp, get_methods));
    if (methods == nullptr || env->ExceptionCheck() != JNI_FALSE) {
        env->ExceptionClear();
        return nullptr;
    }
    jclass int_cls = nullptr;
    {
        jclass integer_cls = env->FindClass("java/lang/Integer");
        jfieldID type_fid = integer_cls ? env->GetStaticFieldID(integer_cls, "TYPE", "Ljava/lang/Class;") : nullptr;
        if (type_fid == nullptr) {
            env->ExceptionClear();
            return nullptr;
        }
        int_cls = static_cast<jclass>(env->GetStaticObjectField(integer_cls, type_fid));
    }

    jmethodID found = nullptr;
    const jsize count = env->GetArrayLength(methods);
    for (jsize i = 0; i < count && found == nullptr; ++i) {
        jobject method = env->GetObjectArrayElement(methods, i);
        auto params = static_cast<jobjectArray>(env->CallObjectMethod(method, get_params));
        jobject ret = env->CallObjectMethod(method, get_return);
        if (params != nullptr && env->GetArrayLength(params) == 5 &&
            env->IsSameObject(ret, m->cls_item_stack) != JNI_FALSE) {
            bool match = true;
            for (jsize p = 0; p < 4 && match; ++p) {
                jobject param = env->GetObjectArrayElement(params, p);
                match = env->IsSameObject(param, int_cls) != JNI_FALSE;
                env->DeleteLocalRef(param);
            }
            jobject last = env->GetObjectArrayElement(params, 4);
            match = match && env->IsSameObject(last, m->cls_entity_player) != JNI_FALSE;
            env->DeleteLocalRef(last);
            if (match) {
                found = env->FromReflectedMethod(method);
            }
        }
        env->DeleteLocalRef(params);
        env->DeleteLocalRef(ret);
        env->DeleteLocalRef(method);
    }
    if (env->ExceptionCheck() != JNI_FALSE) {
        env->ExceptionClear();
        return nullptr;
    }
    return found;
}

// PlayerControllerMP.windowClick(IIIILEntityPlayer;)LItemStack; (1.7.10: bje.a, 1.8.9: bda.a, SRG func_78753_a).
jmethodID resolve_window_click(JNIEnv* env, const mc::Mappings* m) noexcept {
    if (m->cls_player_controller_mp == nullptr) {
        return nullptr;
    }
    const char* name = "a";
    const char* desc = (m->version == 0) ? "(IIIILyz;)Ladd;" : "(IIIILwn;)Lzx;";
    if (m->mapping_flavor != 0) {
        name = (m->mapping_flavor == 1) ? "windowClick" : "func_78753_a";
        desc = "(IIIILnet/minecraft/entity/player/EntityPlayer;)Lnet/minecraft/item/ItemStack;";
    }
    jmethodID mid = env->GetMethodID(m->cls_player_controller_mp, name, desc);
    if (mid == nullptr) {
        env->ExceptionClear();
        if (env->PushLocalFrame(32) == 0) {
            mid = find_window_click_by_signature(env, m);
            env->PopLocalFrame(nullptr);
        } else {
            env->ExceptionClear();
        }
    }
    return mid;
}

bool should_drop_item(int32_t item_id) noexcept {
    const FastDropState& s = g_fast_drop;
    if (s.all_items.value) {
        return true;
    }
    switch (item_id) {
        case kItemIronIngot: return s.iron.value;
        case kItemGoldIngot: return s.gold.value;
        case kItemDiamond: return s.diamond.value;
        case kItemEmerald: return s.emerald.value;
        default: break;
    }
    return mc::item_filter_list_contains_id(&s.extra_items_list, item_id);
}

bool nothing_selected() noexcept {
    const FastDropState& s = g_fast_drop;
    return !s.all_items.value && !s.iron.value && !s.gold.value && !s.diamond.value && !s.emerald.value &&
           s.extra_items_list.count == 0;
}

// Body of on_game_tick once the player is below the trigger height, run inside its own JNI local frame.
void drop_selected_items(events::GameContext* ctx) noexcept {
    FastDropState& s = g_fast_drop;
    events::JniContext* jni = ctx->jni;
    JNIEnv* env = jni->env;

    // Window 0 is only the open container while no other container (chest, furnace...) is shown.
    jobject screen = mc::mc_get_gui_container_screen(jni, ctx->minecraft);
    if (screen != nullptr && !mc::is_gui_inventory(jni, screen)) {
        return;
    }
    jobject controller = mc::mc_get_player_controller(jni, ctx->minecraft);
    jobjectArray main_inv = mc::inv_player_get_main_inventory(jni, mc::player_get_inventory(jni, ctx->local_player));
    if (controller == nullptr || main_inv == nullptr) {
        return;
    }

    int32_t budget = static_cast<int32_t>(s.drops_per_tick.value + 0.5f);
    for (int32_t index = 0; index < kMainInventorySize && budget > 0; ++index) {
        const int32_t slot = index < 9 ? kHotbarContainerSlotBase + index : index;
        const uint64_t bit = 1ULL << slot;
        if ((s.thrown_slots & bit) != 0ULL) {
            continue;
        }
        jobject stack = env->GetObjectArrayElement(main_inv, index);
        if (stack == nullptr) {
            continue;
        }
        jobject item = mc::item_stack_get_item(jni, stack);
        const int32_t item_id = item != nullptr ? mc::item_get_id(jni, item) : 0;
        env->DeleteLocalRef(item);
        env->DeleteLocalRef(stack);
        if (item_id == 0 || !should_drop_item(item_id)) {
            continue;
        }

        jobject result = env->CallObjectMethod(controller, s.mid_window_click, kPlayerWindowId, slot,
                                               kThrowWholeStackButton, kClickModeThrow, ctx->local_player);
        if (env->ExceptionCheck() != JNI_FALSE) {
            env->ExceptionClear();
            return;
        }
        env->DeleteLocalRef(result);
        s.thrown_slots |= bit;
        --budget;
    }
}

void on_game_tick(void* event) noexcept {
    FastDropState& s = g_fast_drop;
    events::GameContext* ctx = static_cast<events::ContextEvent*>(event)->ctx;
    if (ctx->local_player == nullptr || ctx->world == nullptr) {
        s.thrown_slots = 0;
        return;
    }
    events::JniContext* jni = ctx->jni;

    // Cheap path every tick: a single field read.
    const double y = jni->env->GetDoubleField(ctx->local_player, jni->mappings->fid_entity_pos_y);
    if (y >= static_cast<double>(s.trigger_y.value)) {
        s.thrown_slots = 0;
        return;
    }
    if (nothing_selected() || mc::entity_is_dead(jni, ctx->local_player)) {
        return;
    }

    JNIEnv* env = jni->env;
    if (!s.window_click_resolved) {
        s.mid_window_click = resolve_window_click(env, jni->mappings);
        s.window_click_resolved = true;
    }
    if (s.mid_window_click == nullptr) {
        return;
    }

    if (env->PushLocalFrame(16) != 0) {
        env->ExceptionClear();
        return;
    }
    drop_selected_items(ctx);
    env->PopLocalFrame(nullptr);
}

void on_client_shutdown(void* /*event*/) noexcept {
    g_fast_drop.extra_items_list.clear_and_free();
    g_fast_drop.mid_window_click = nullptr;
    g_fast_drop.window_click_resolved = false;
}

void render_settings(gui::ClickGui* gui, gui::GuiRenderer* renderer) noexcept {
    FastDropState& s = g_fast_drop;
    gui::widgets::render_section_header(gui, renderer, "Main");
    s.trigger_y.render(gui, renderer);
    s.drops_per_tick.render(gui, renderer);

    gui::widgets::render_section_header(gui, renderer, "Items");
    s.all_items.render(gui, renderer);
    if (!s.all_items.value) {
        s.iron.render(gui, renderer);
        s.gold.render(gui, renderer);
        s.diamond.render(gui, renderer);
        s.emerald.render(gui, renderer);
        s.extra_items.render(gui, renderer);
    }
}

void visit_config(config::ConfigArchive* archive) noexcept {
    FastDropState& s = g_fast_drop;
    s.trigger_y.visit(archive, "trigger_y");
    s.drops_per_tick.visit(archive, "drops_per_tick");
    s.all_items.visit(archive, "all_items");
    s.iron.visit(archive, "iron");
    s.gold.visit(archive, "gold");
    s.diamond.visit(archive, "diamond");
    s.emerald.visit(archive, "emerald");
    s.extra_items.visit(archive, "extra_items");
}

} // namespace

events::Module* get_fast_drop_module() noexcept {
    return &g_fast_drop.base;
}

} // namespace slinky::modules
