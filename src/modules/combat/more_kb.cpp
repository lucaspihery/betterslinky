#include "modules/combat/more_kb.hpp"

#include <cmath>
#include <cstdio>

#include "config/settings.hpp"
#include "gui/widgets.hpp"
#include "minecraft/mc_wrappers.hpp"
#include "util/math.hpp"

// Sends sprint packets right after a hit so that the server counts the next one as a sprint hit.
// 1.8.9 only: the packet and field names below are not verified for 1.7.10.
namespace slinky::modules {

namespace {

constexpr const char* kModeOptions[] = {
    "Packet",
    "Double packet",
    "Less packet",
};
constexpr int kModeDoublePacket = 1;
constexpr int kModeLessPacket = 2;

constexpr jint kMopEntity = 2;
// Ordinals of C0BPacketEntityAction.Action.
constexpr jsize kStartSprinting = 3;
constexpr jsize kStopSprinting = 4;

config::ModeSetting s_mode{{}, "Mode", 3, 0, kModeOptions, 0, 0, false, {}};
config::BoolSetting s_only_ground{{}, "Only on ground", true, true, {}};
config::BoolSetting s_intelligent{{}, "Only if target faces you", false, false, {}};

// Looked up once. The names are obfuscated (vanilla, Lunar), MCP and SRG.
struct Lookups {
    bool resolved = false;
    jmethodID packet_init = nullptr; // C0BPacketEntityAction(Entity, Action)
    jobject start = nullptr;         // GlobalRefs to the two actions.
    jobject stop = nullptr;
    jfieldID head_yaw = nullptr;     // EntityLivingBase.rotationYawHead
};
Lookups s_lookups{};

#define ACTION "Lnet/minecraft/network/play/client/C0BPacketEntityAction$Action;"

void resolve_lookups(events::JniContext* jni, jobject target) noexcept {
    s_lookups.resolved = true;
    JNIEnv* env = jni->env;
    if (env->PushLocalFrame(16) != 0) {
        return;
    }
    jclass packet_cls = jni->mappings->cls_c0b_packet_entity_action;
    for (const char* signature : {"(Lpk;Lis$a;)V", "(Lnet/minecraft/entity/Entity;" ACTION ")V"}) {
        s_lookups.packet_init = env->GetMethodID(packet_cls, "<init>", signature);
        if (s_lookups.packet_init != nullptr) {
            break;
        }
        env->ExceptionClear();
    }

    // The enum class is the type of the packet's action field.
    jobject field = env->ToReflectedField(packet_cls, jni->mappings->fid_c0b_action, JNI_FALSE);
    jclass field_cls = env->FindClass("java/lang/reflect/Field");
    jclass class_cls = env->FindClass("java/lang/Class");
    if (field != nullptr && field_cls != nullptr && class_cls != nullptr) {
        jmethodID get_type = env->GetMethodID(field_cls, "getType", "()Ljava/lang/Class;");
        jmethodID get_constants = env->GetMethodID(class_cls, "getEnumConstants", "()[Ljava/lang/Object;");
        jobject type = env->CallObjectMethod(field, get_type);
        auto actions = static_cast<jobjectArray>(env->CallObjectMethod(type, get_constants));
        if (actions != nullptr && env->GetArrayLength(actions) > kStopSprinting) {
            s_lookups.start = env->NewGlobalRef(env->GetObjectArrayElement(actions, kStartSprinting));
            s_lookups.stop = env->NewGlobalRef(env->GetObjectArrayElement(actions, kStopSprinting));
        }
    }

    for (const char* name : {"aK", "rotationYawHead", "field_70759_as"}) {
        s_lookups.head_yaw = env->GetFieldID(env->GetObjectClass(target), name, "F");
        if (s_lookups.head_yaw != nullptr) {
            break;
        }
        env->ExceptionClear();
    }
    if (env->ExceptionCheck() != JNI_FALSE) {
        env->ExceptionClear();
    }
    env->PopLocalFrame(nullptr);
}

#undef ACTION

bool target_faces_away(events::GameContext* ctx, jobject target) noexcept {
    if (s_lookups.head_yaw == nullptr) {
        return false;
    }
    events::JniContext* jni = ctx->jni;
    const math::Vec3d own = minecraft::entity_get_position(jni, ctx->local_player);
    const math::Vec3d other = minecraft::entity_get_position(jni, target);
    const float yaw_to_us = static_cast<float>(
        std::atan2(own.z - other.z, own.x - other.x) * 180.0 / math::kPi - 90.0);
    const float head_yaw = jni->env->GetFloatField(target, s_lookups.head_yaw);
    return std::fabs(math::wrap_degrees_180(yaw_to_us - head_yaw)) > 120.0f;
}

void send_action(events::JniContext* jni, jobject net_manager, jobject player, jobject action) noexcept {
    JNIEnv* env = jni->env;
    jobject packet = env->NewObject(
        jni->mappings->cls_c0b_packet_entity_action, s_lookups.packet_init, player, action);
    if (packet != nullptr) {
        minecraft::network_manager_send_packet_1_8(jni, net_manager, packet);
        env->DeleteLocalRef(packet);
    }
}

void on_pre_living_update(void* raw_event) noexcept {
    events::GameContext* ctx = static_cast<events::ContextEvent*>(raw_event)->ctx;
    events::JniContext* jni = ctx->jni;
    if (!ctx->in_game_focus || jni->mappings->version == 0 || ctx->local_player == nullptr) {
        return;
    }

    jobject mop = minecraft::mc_get_object_mouse_over(jni, ctx->minecraft);
    if (mop == nullptr || minecraft::mop_get_type_ordinal(jni, mop) != kMopEntity) {
        return;
    }
    jobject hit = minecraft::mop_get_entity_hit(jni, mop);
    jobject target = (hit != nullptr) ? minecraft::as_entity_living_base(jni, hit) : nullptr;
    // A hurt time of 10 means the hit has just landed.
    if (target == nullptr || minecraft::living_get_hurt_time(jni, target) != 10) {
        return;
    }
    // Only while running forward: sprinting in any other direction is not possible.
    if (minecraft::living_get_move_forward(jni, ctx->local_player) <= 0.0f ||
        (s_only_ground.value && !minecraft::entity_is_on_ground(jni, ctx->local_player))) {
        return;
    }

    if (!s_lookups.resolved) {
        resolve_lookups(jni, target);
    }
    if (s_lookups.packet_init == nullptr || s_lookups.start == nullptr || s_lookups.stop == nullptr) {
        return;
    }
    if (s_intelligent.value && target_faces_away(ctx, target)) {
        return;
    }

    jobject net_handler = minecraft::mc_get_net_handler(jni, ctx->minecraft);
    jobject net_manager = (net_handler != nullptr)
        ? minecraft::net_handler_get_network_manager(jni, net_handler)
        : nullptr;
    if (net_manager == nullptr) {
        return;
    }

    if (s_mode.value == kModeLessPacket) {
        if (minecraft::entity_is_sprinting(jni, ctx->local_player)) {
            minecraft::entity_set_sprinting(jni, ctx->local_player, false);
        }
        send_action(jni, net_manager, ctx->local_player, s_lookups.start);
    } else {
        const int rounds = (s_mode.value == kModeDoublePacket) ? 2 : 1;
        for (int i = 0; i < rounds; ++i) {
            send_action(jni, net_manager, ctx->local_player, s_lookups.stop);
            send_action(jni, net_manager, ctx->local_player, s_lookups.start);
        }
    }
    minecraft::entity_set_sprinting(jni, ctx->local_player, true);
}

void render_settings(gui::ClickGui* gui, gui::GuiRenderer* renderer) noexcept {
    gui::widgets::render_section_header(gui, renderer, "Main");
    s_mode.render(gui, renderer);
    gui::widgets::render_section_header(gui, renderer, "Conditions");
    s_only_ground.render(gui, renderer);
    s_intelligent.render(gui, renderer);
}

void visit_config(config::ConfigArchive* ar) noexcept {
    s_mode.visit(ar, "mode");
    s_only_ground.visit(ar, "only_ground");
    s_intelligent.visit(ar, "intelligent");
}

int format_hud_tag(char* out_buf) noexcept {
    return std::snprintf(out_buf, 32, "%s", kModeOptions[s_mode.value]);
}

events::Module create_module() noexcept {
    events::Module mod{};
    mod.name = "More KB";
    mod.description = "Deals more knockback with sprint packets.";
    mod.category = events::ModuleCategory::Combat;
    mod.events[events::kEventPreLivingUpdate] = {&on_pre_living_update, -110};
    mod.render_settings = &render_settings;
    mod.visit_config = &visit_config;
    mod.format_hud_tag = &format_hud_tag;
    return mod;
}

} // namespace

events::Module* get_more_kb_module() noexcept {
    static events::Module s_module = create_module();
    return &s_module;
}

} // namespace slinky::modules
