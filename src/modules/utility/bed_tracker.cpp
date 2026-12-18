#include "modules/utility/bed_tracker.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <glad/glad.h>

#include "config/settings.hpp"
#include "gui/widgets.hpp"
#include "minecraft/game_helpers.hpp"
#include "modules/visual/notifications.hpp"
#include "util/alert_sound.hpp"
#include "util/math.hpp"
#include "util/time.hpp"

namespace slinky::modules {

namespace {

constexpr int kBedBlockId = 26;
constexpr int kScanRadius = 25;
constexpr double kScanDelaySeconds = 3.0; // Between the spawn position packet and the bed search.
constexpr int kEnderPearlEntityType = 14;
constexpr int kEnderPearlItemId = 368;
constexpr double kBedCheckInterval = 0.5; // Seconds between two looks at the bed block.
constexpr size_t kMaxHudPlayers = 5;

// UTF-16 server messages announcing the start of a BedWars game (§ = formatting code prefix).
constexpr const char16_t* kGameStartMessages[] = {
    u"§e§lProtect your bed and destroy the enemy bed",
    u"§e§lDestroy the enemy bed and then eliminate them",
};

// CoralMC only counts down: the last tick comes just before the teleport to the islands. Compared
// without formatting codes, and only at the start of a line so that players cannot trigger it.
constexpr const char16_t* kCoralGameStartMessage = u"La partie commence dans 1 seconde";

std::u16string strip_formatting(const std::u16string& text) {
    std::u16string plain;
    plain.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == u'§') {
            ++i; // Skip the code character too.
        } else {
            plain.push_back(text[i]);
        }
    }
    return plain;
}

#define SEC "\xC2\xA7"

constexpr const char* kMacroCommands[] = {"/lobby", "/hub", "/l", "/rejoin"};
constexpr const char* kHudCorners[] = {"Top left", "Top right", "Bottom left", "Bottom right"};

config::BoolSetting s_alerts{{}, "Alerts", true, true, {}};
config::FloatSetting s_alert_range{{}, "Range", "%.0f blocks", 1.0f, 0.0f, 8.0f, 128.0f, 48.0f, 48.0f};
config::BoolSetting s_alert_pearl{{}, "On ender pearl", true, true, {}};
config::BoolSetting s_sound{{}, "Sound", true, true, {}};
config::ModeSetting s_sound_style{{}, "Sound style", sound::kStyleCount, 0, sound::kStyleNames, 0, 0, false, {}};
config::FloatSetting s_sound_volume{{}, "Volume", "%.0f%%", 0.05f, 100.0f, 0.0f, 1.0f, 0.6f, 0.6f};
config::FloatSetting s_alert_frequency{{}, "Frequency", "%.0f s", 1.0f, 0.0f, 1.0f, 30.0f, 5.0f, 5.0f};
config::BoolSetting s_macro{{}, "Run command", false, false, {}};
config::FloatSetting s_macro_range{{}, "Command range", "%.0f blocks", 1.0f, 0.0f, 8.0f, 128.0f, 24.0f, 24.0f};
config::BoolSetting s_macro_pearl{{}, "Command on ender pearl", false, false, {}};
config::ModeSetting s_macro_command{{}, "Command", 4, 0, kMacroCommands, 0, 0, false, {}};
config::FloatSetting s_macro_delay{{}, "Command delay", "%.0f s", 1.0f, 0.0f, 1.0f, 10.0f, 1.0f, 1.0f};
config::BoolSetting s_hud{{}, "Show HUD", true, true, {}};
config::BoolSetting s_hud_players{{}, "Show nearby players", true, true, {}};
config::ModeSetting s_hud_corner{{}, "Position", 4, 0, kHudCorners, 0, 0, false, {}};
config::FloatSetting s_hud_scale{{}, "Scale", "%.2fx", 0.05f, 0.0f, 0.5f, 1.5f, 1.0f, 1.0f};

// Written on the Netty thread, consumed on the game thread.
std::atomic<bool> s_reset_requested{false};
std::atomic<bool> s_waiting_for_spawn{false};
std::atomic<double> s_scan_at{0.0};

// Netty thread only: the IChatComponent field of each packet class seen so far (nullptr = none).
struct PacketClassInfo {
    jclass cls = nullptr;
    jfieldID chat_field = nullptr;
};
std::vector<PacketClassInfo> s_packet_classes;

// Game thread state.
jobject s_world = nullptr; // GlobalRef
bool s_has_bed = false;
bool s_bed_destroyed = false; // The bed was found, then broken: no more alerts this game.
int s_bed_missing_checks = 0;
double s_next_bed_check = 0.0;
minecraft::Vec3i s_bed{};
// Enemies within alert range of the bed, nearest first, for the HUD.
struct NearbyPlayer {
    std::string display;
    int distance;
};
std::vector<NearbyPlayer> s_nearby_players;
int s_distance = 0;
double s_last_macro = 0.0;
double s_volume_preview_at = 0.0; // GUI thread: pending volume preview.
std::unordered_map<std::string, double> s_alert_times;
std::unordered_set<int> s_seen_pearls;
std::unordered_set<std::string> s_team_players;

std::string to_utf8(JNIEnv* env, jstring text) {
    if (text == nullptr) {
        return {};
    }
    const char* chars = env->GetStringUTFChars(text, nullptr);
    if (chars == nullptr) {
        return {};
    }
    std::string result = chars;
    env->ReleaseStringUTFChars(text, chars);
    return result;
}

// Finds the IChatComponent instance field of `cls` through reflection, so that no obfuscated
// chat packet name is needed.
jfieldID find_chat_field(events::JniContext* jni, jclass cls) noexcept {
    JNIEnv* env = jni->env;
    if (env->PushLocalFrame(64) != 0) {
        return nullptr;
    }
    jfieldID result = nullptr;
    jclass class_cls = env->FindClass("java/lang/Class");
    jclass field_cls = env->FindClass("java/lang/reflect/Field");
    if (class_cls != nullptr && field_cls != nullptr) {
        jmethodID get_fields =
            env->GetMethodID(class_cls, "getDeclaredFields", "()[Ljava/lang/reflect/Field;");
        jmethodID get_type = env->GetMethodID(field_cls, "getType", "()Ljava/lang/Class;");
        jmethodID get_modifiers = env->GetMethodID(field_cls, "getModifiers", "()I");
        auto fields = static_cast<jobjectArray>(env->CallObjectMethod(cls, get_fields));
        const jsize count = (fields != nullptr) ? env->GetArrayLength(fields) : 0;
        for (jsize i = 0; i < count && result == nullptr; ++i) {
            jobject field = env->GetObjectArrayElement(fields, i);
            constexpr jint kStatic = 0x8;
            if ((env->CallIntMethod(field, get_modifiers) & kStatic) == 0) {
                jobject type = env->CallObjectMethod(field, get_type);
                if (env->IsSameObject(type, jni->mappings->cls_ichat_component) != JNI_FALSE) {
                    result = env->FromReflectedField(field);
                }
                env->DeleteLocalRef(type);
            }
            env->DeleteLocalRef(field);
        }
    }
    if (env->ExceptionCheck() != JNI_FALSE) {
        env->ExceptionClear();
        result = nullptr;
    }
    env->PopLocalFrame(nullptr);
    return result;
}

bool is_game_start_packet(events::JniContext* jni, jobject packet) {
    JNIEnv* env = jni->env;
    jclass cls = env->GetObjectClass(packet);
    const PacketClassInfo* info = nullptr;
    for (const PacketClassInfo& entry : s_packet_classes) {
        if (env->IsSameObject(entry.cls, cls) != JNI_FALSE) {
            info = &entry;
            break;
        }
    }
    if (info == nullptr) {
        PacketClassInfo entry;
        entry.chat_field = find_chat_field(jni, cls);
        entry.cls = static_cast<jclass>(env->NewGlobalRef(cls));
        s_packet_classes.push_back(entry);
        info = &s_packet_classes.back();
    }
    env->DeleteLocalRef(cls);
    if (info->chat_field == nullptr) {
        return false;
    }

    bool found = false;
    jobject component = env->GetObjectField(packet, info->chat_field);
    if (component != nullptr) {
        jstring text = minecraft::chat_component_get_formatted_text(jni, component);
        if (text != nullptr) {
            const jsize length = env->GetStringLength(text);
            std::u16string buffer(static_cast<size_t>(length), u'\0');
            env->GetStringRegion(text, 0, length, reinterpret_cast<jchar*>(buffer.data()));
            for (const char16_t* marker : kGameStartMessages) {
                found = found || buffer.find(marker) != std::u16string::npos;
            }
            found = found || strip_formatting(buffer).rfind(kCoralGameStartMessage, 0) == 0;
            env->DeleteLocalRef(text);
        }
        env->DeleteLocalRef(component);
    }
    return found;
}

void on_incoming_packet(void* raw_event) noexcept {
    auto* ev = static_cast<events::NettyPacketEvent*>(raw_event);
    if (ev->elapsed_ms != 0 || ev->packet == nullptr) {
        return;
    }
    if (minecraft::as_packet_s08_player_pos_look(ev->jni, ev->packet) != nullptr) {
        if (s_waiting_for_spawn.exchange(false)) {
            s_scan_at.store(time::now_seconds() + kScanDelaySeconds);
        }
        return;
    }
    if (is_game_start_packet(ev->jni, ev->packet)) {
        s_reset_requested.store(true);
        s_waiting_for_spawn.store(true);
    }
}

void reset_game_state() {
    s_has_bed = false;
    s_bed_destroyed = false;
    s_bed_missing_checks = 0;
    s_next_bed_check = 0.0;
    s_nearby_players.clear();
    s_alert_times.clear();
    s_seen_pearls.clear();
    s_team_players.clear();
}

// Drops the § formatting codes (UTF-8 "\xC2\xA7" and the code character after it).
std::string strip_formatting_utf8(const std::string& text) {
    std::string plain;
    plain.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text.compare(i, 2, SEC) == 0) {
            i += 2; // The code character is skipped by the loop's increment.
        } else {
            plain.push_back(text[i]);
        }
    }
    return plain;
}

// A Betterslinky notification, or a chat line when notifications are off or hidden.
void alert(events::JniContext* jni, NotificationKind kind, const std::string& message) noexcept {
    try {
        if (post_notification(kind, ("Bed Tracker: " + strip_formatting_utf8(message)).c_str())) {
            return;
        }
        minecraft::print_client_chat(jni, "%s", (SEC "b[Bed Tracker] " + message).c_str());
    } catch (...) {
    }
}

void play_alert_sound(float pitch) noexcept {
    const int style = std::clamp(s_sound_style.value, 0, sound::kStyleCount - 1);
    sound::play(static_cast<sound::Style>(style), pitch, s_sound_volume.value);
}

// Dead players linger for the death animation (health 0), and on BedWars servers they then
// float around as invisible spectators until they respawn. Neither is a threat to the bed.
// An enemy under an invisibility potion is still one: unlike a spectator, they hold an item or
// wear armour, so only an invisible player with empty hands and no armour is skipped.
bool is_dead_or_spectating(events::JniContext* jni, jobject player, jobject local_player) noexcept {
    JNIEnv* env = jni->env;
    if (minecraft::entity_is_dead(jni, player) || minecraft::living_get_health(jni, player) <= 0.0f) {
        return true;
    }
    if (!minecraft::player_is_invisible_to_player(jni, player, local_player)) {
        return false;
    }
    for (int32_t slot = 0; slot <= 4; ++slot) { // 0 = held item, 1-4 = armour.
        jobject item = minecraft::player_get_equipment_in_slot(jni, player, slot);
        if (item != nullptr) {
            env->DeleteLocalRef(item);
            return false;
        }
    }
    return true;
}

void send_chat_command(events::GameContext* ctx, const char* command) noexcept {
    events::JniContext* jni = ctx->jni;
    JNIEnv* env = jni->env;
    jmethodID init = env->GetMethodID(
        jni->mappings->cls_c01_packet_chat_message, "<init>", "(Ljava/lang/String;)V");
    if (init == nullptr) {
        env->ExceptionClear();
        return;
    }
    jobject net_handler = minecraft::mc_get_net_handler(jni, ctx->minecraft);
    if (net_handler == nullptr) {
        return;
    }
    jobject net_manager = minecraft::net_handler_get_network_manager(jni, net_handler);
    jstring text = env->NewStringUTF(command);
    jobject packet = env->NewObject(jni->mappings->cls_c01_packet_chat_message, init, text);
    if (net_manager != nullptr && packet != nullptr) {
        minecraft::network_manager_send_packet_no_event(jni, net_manager, packet);
    }
}

// True when the chunk holding the bed is loaded and the bed block is gone. An unloaded chunk
// (the client returns an empty chunk full of air) says nothing, so it never counts as destroyed.
bool bed_block_is_gone(events::GameContext* ctx) noexcept {
    events::JniContext* jni = ctx->jni;
    JNIEnv* env = jni->env;
    if (env->PushLocalFrame(16) != 0) {
        env->ExceptionClear();
        return false;
    }
    bool gone = false;
    jobject chunk = minecraft::world_get_chunk_from_chunk_coords(jni, ctx->world, s_bed.x >> 4, s_bed.z >> 4);
    if (chunk != nullptr && env->ExceptionCheck() == JNI_FALSE) {
        jclass chunk_class = env->GetObjectClass(chunk);
        const bool real_chunk = env->IsSameObject(chunk_class, jni->mappings->cls_chunk) != JNI_FALSE;
        if (real_chunk) {
            jobject block = minecraft::world_get_block(jni, ctx->world, s_bed.x, s_bed.y, s_bed.z);
            if (block != nullptr && env->ExceptionCheck() == JNI_FALSE) {
                gone = minecraft::block_get_id(jni, block) != kBedBlockId;
            }
        }
    }
    if (env->ExceptionCheck() != JNI_FALSE) {
        env->ExceptionClear();
        gone = false;
    }
    env->PopLocalFrame(nullptr);
    return gone;
}

// Two missing looks in a row (half a second apart) mark the bed as destroyed.
void check_bed(events::GameContext* ctx, double now) noexcept {
    if (now < s_next_bed_check) {
        return;
    }
    s_next_bed_check = now + kBedCheckInterval;
    s_bed_missing_checks = bed_block_is_gone(ctx) ? s_bed_missing_checks + 1 : 0;
    if (s_bed_missing_checks >= 2) {
        s_bed_destroyed = true;
        s_nearby_players.clear();
        alert(ctx->jni, NotificationKind::Alert, SEC "cYour bed was destroyed. " SEC "7Alerts are off until the next game.");
    }
}

void scan_for_bed(events::GameContext* ctx) noexcept {
    const math::AABB box = minecraft::aabb_to_aabb(
        ctx->jni, minecraft::entity_get_bounding_box(ctx->jni, ctx->local_player));
    const minecraft::Vec3i center{
        static_cast<int32_t>(std::floor((box.min.x + box.max.x) * 0.5)),
        static_cast<int32_t>(std::floor(box.min.y + 1.62)),
        static_cast<int32_t>(std::floor((box.min.z + box.max.z) * 0.5)),
    };
    minecraft::Vec3i bed{};
    if (!find_nearest_bed(ctx, center, kScanRadius, &bed)) {
        alert(ctx->jni, NotificationKind::Error, SEC "cGame started, but no bed was found nearby");
        return;
    }
    s_bed = bed;
    s_has_bed = true;
    s_bed_destroyed = false;
    s_bed_missing_checks = 0;
    char message[128];
    std::snprintf(message, sizeof(message), SEC "fWhitelisted your bed at (%d, %d, %d)", bed.x, bed.y, bed.z);
    alert(ctx->jni, NotificationKind::Success, message);
}

// A different world forgets the bed (and a pending spawn packet).
void sync_world(events::GameContext* ctx) noexcept {
    JNIEnv* env = ctx->jni->env;
    if (s_world != nullptr && env->IsSameObject(s_world, ctx->world) != JNI_FALSE) {
        return;
    }
    if (s_world != nullptr) {
        env->DeleteGlobalRef(s_world);
        s_waiting_for_spawn.store(false);
        s_scan_at.store(0.0);
        reset_game_state();
    }
    s_world = env->NewGlobalRef(ctx->world);
}

void on_post_living_update(void* raw_event) noexcept {
    events::GameContext* ctx = static_cast<events::ContextEvent*>(raw_event)->ctx;
    if (ctx->local_player == nullptr || ctx->world == nullptr) {
        return;
    }
    events::JniContext* jni = ctx->jni;
    JNIEnv* env = jni->env;

    sync_world(ctx);
    if (s_reset_requested.exchange(false)) {
        reset_game_state();
    }
    const double now = time::now_seconds();
    const double scan_at = s_scan_at.load();
    if (scan_at != 0.0 && now >= scan_at) {
        s_scan_at.store(0.0);
        scan_for_bed(ctx);
    }
    if (!s_has_bed || s_bed_destroyed) {
        return;
    }
    check_bed(ctx, now);
    if (s_bed_destroyed) {
        return;
    }

    const math::Vec3d own_pos = minecraft::entity_get_position(jni, ctx->local_player);
    const double own_dx = own_pos.x - s_bed.x;
    const double own_dz = own_pos.z - s_bed.z;
    s_distance = static_cast<int>(std::sqrt(own_dx * own_dx + own_dz * own_dz)) + 1;
    const math::Vec3d bed_center = math::make_vec3(s_bed.x + 0.5, s_bed.y + 0.5, s_bed.z + 0.5);

    // Enemy near the bed: normal pitch. Ender pearl only: a lower version of the same sound.
    bool play_sound = false;
    bool sound_near_bed = false;
    bool run_macro = false;
    const double alert_delay = s_alert_frequency.value;
    const bool macro_ready = now - s_last_macro >= s_macro_delay.value;
    s_nearby_players.clear();

    jobject entities = minecraft::world_get_loaded_entity_list(jni, ctx->world);
    const int32_t entity_count = minecraft::java_list_size(jni, entities);
    for (int32_t i = 0; i < entity_count; ++i) {
        jobject entity = minecraft::java_list_get(jni, entities, i);
        if (minecraft::entity_get_type_id(jni, entity) == kEnderPearlEntityType &&
            s_seen_pearls.insert(minecraft::entity_get_id(jni, entity)).second) {
            if (s_alert_pearl.value) {
                alert(jni, NotificationKind::Alert, SEC "fDetected " SEC "5Ender Pearl");
                play_sound = true;
            }
            run_macro = run_macro || (s_macro_pearl.value && macro_ready);
        }
        env->DeleteLocalRef(entity);
    }

    const uint16_t own_color = minecraft::entity_get_team_color_code(jni, ctx->local_player);
    jobject players = minecraft::world_get_player_entities(jni, ctx->world);
    const int32_t player_count = minecraft::java_list_size(jni, players);
    for (int32_t i = 0; i < player_count; ++i) {
        if (env->PushLocalFrame(32) != 0) {
            break;
        }
        jobject other = minecraft::java_list_get(jni, players, i);
        if (env->IsSameObject(other, ctx->local_player) == JNI_FALSE &&
            !minecraft::player_has_tag_flags(jni, other, minecraft::kPlayerTagExcludedMask) &&
            !is_dead_or_spectating(jni, other, ctx->local_player)) {
            const std::string name = to_utf8(env, minecraft::entity_get_name(jni, other));
            if (s_team_players.count(name) == 0 &&
                minecraft::entity_get_team_color_code(jni, other) == own_color) {
                s_team_players.insert(name);
            }
            if (s_team_players.count(name) == 0) {
                const double distance =
                    std::sqrt(math::vec3_dist_sq(minecraft::entity_get_position(jni, other), bed_center));
                jobject held = minecraft::player_get_held_item(jni, other);
                const bool holds_pearl =
                    held != nullptr && minecraft::item_get_id(jni, held) == kEnderPearlItemId;

                const bool in_range = distance < s_alert_range.value;
                const bool near_bed = s_alerts.value && in_range;
                const bool pearl = s_alert_pearl.value && holds_pearl;
                const auto last = s_alert_times.find(name);
                const bool should_alert =
                    (near_bed || pearl) && (last == s_alert_times.end() || now - last->second >= alert_delay);
                std::string display;
                if (should_alert || (in_range && s_hud_players.value)) {
                    jobject component = minecraft::entity_get_display_name(jni, other);
                    display = component != nullptr
                        ? to_utf8(env, minecraft::chat_component_get_formatted_text(jni, component))
                        : name;
                }
                if (in_range && s_hud_players.value) {
                    s_nearby_players.push_back({display, static_cast<int>(distance) + 1});
                }
                if (should_alert) {
                    s_alert_times[name] = now;
                    if (near_bed) {
                        sound_near_bed = true;
                        alert(jni, NotificationKind::Alert, display + SEC "r " SEC "fis " +
                                       std::to_string(static_cast<int>(distance) + 1) + " blocks away from your bed");
                    } else {
                        alert(jni, NotificationKind::Alert, display + SEC "r " SEC "fhas " SEC "5Ender Pearl");
                    }
                    play_sound = true;
                }
                if (macro_ready && ((s_macro.value && distance < s_macro_range.value) ||
                                    (s_macro_pearl.value && holds_pearl))) {
                    run_macro = true;
                }
            }
        }
        env->PopLocalFrame(nullptr);
    }

    std::sort(s_nearby_players.begin(), s_nearby_players.end(),
              [](const NearbyPlayer& a, const NearbyPlayer& b) { return a.distance < b.distance; });
    if (s_nearby_players.size() > kMaxHudPlayers) {
        s_nearby_players.resize(kMaxHudPlayers);
    }

    if (play_sound && s_sound.value) {
        play_alert_sound(sound_near_bed ? 1.0f : 0.75f);
    }
    if (run_macro) {
        s_last_macro = now;
        const char* command = kMacroCommands[std::clamp(s_macro_command.value, 0, 3)];
        alert(jni, NotificationKind::Info, std::string(SEC "fRunning " SEC "6") + command);
        send_chat_command(ctx, command);
    }
}

// "Bed: true | Distance: N" in a screen corner, drawn with the game's font, followed by the
// enemies near the bed (nearest first).
void on_render_world_2d(void* raw_event) noexcept {
    const auto* ev = static_cast<const events::RenderWorld2DProjEvent*>(raw_event);
    events::GameContext* ctx = ev->ctx;
    if (!s_hud.value || !ctx->in_game_focus) {
        return;
    }
    events::JniContext* jni = ctx->jni;
    JNIEnv* env = jni->env;
    jobject render_manager = minecraft::mc_get_render_manager(jni, ctx->minecraft);
    jobject font_renderer = minecraft::render_manager_get_font_renderer(jni, render_manager);
    if (font_renderer == nullptr) {
        return;
    }

    std::vector<std::string> lines;
    char text[96];
    if (s_has_bed && s_bed_destroyed) {
        std::snprintf(text, sizeof(text), SEC "fBed: " SEC "cdestroyed");
    } else if (s_has_bed) {
        const char* color = (s_distance <= 107) ? SEC "a" : (s_distance <= 121 ? SEC "e" : SEC "c");
        std::snprintf(text, sizeof(text), SEC "fBed: " SEC "atrue " SEC "7| " SEC "fDistance: %s%d", color,
                      s_distance);
    } else {
        std::snprintf(text, sizeof(text), SEC "fBed: " SEC "cfalse");
    }
    lines.emplace_back(text);
    if (s_hud_players.value && s_has_bed && !s_bed_destroyed) {
        for (const NearbyPlayer& player : s_nearby_players) {
            const char* color = (player.distance <= 10) ? SEC "c" : (player.distance <= 25 ? SEC "6" : SEC "e");
            lines.push_back(player.display + SEC "r " SEC "7- " + color + std::to_string(player.distance) + "m");
        }
    }

    const float gui_scale = std::max(2.0f, std::floor(ev->viewport_size.y / 360.0f));
    const float scale = s_hud_scale.value * gui_scale;
    const float margin = 3.0f * gui_scale;
    const float line_height = 10.0f * scale;
    const bool right = (s_hud_corner.value & 1) != 0;
    const bool bottom = s_hud_corner.value >= 2;
    const float block_height = line_height * static_cast<float>(lines.size()) - 1.0f * scale;
    const float top = bottom ? ev->viewport_size.y - margin - block_height : margin;

    if (ev->is_hand_pass) {
        minecraft::gl_state_enable_texture_2d(jni);
        minecraft::gl_state_color(jni, 1.0f, 1.0f, 1.0f, 1.0f);
    } else {
        glEnable(GL_TEXTURE_2D);
    }
    for (size_t i = 0; i < lines.size(); ++i) {
        jstring label = env->NewStringUTF(lines[i].c_str());
        if (label == nullptr) {
            env->ExceptionClear();
            continue;
        }
        const float width =
            static_cast<float>(minecraft::font_renderer_get_string_width(jni, font_renderer, label)) * scale;
        const float x = right ? ev->viewport_size.x - margin - width : margin;
        const float y = top + line_height * static_cast<float>(i);
        glPushMatrix();
        glTranslatef(x, y, 0.0f);
        glScalef(scale, scale, 1.0f);
        minecraft::font_renderer_draw_string(jni, font_renderer, label, 0.0f, 0.0f, -1, true);
        glPopMatrix();
        env->DeleteLocalRef(label);
    }
    if (ev->is_hand_pass) {
        minecraft::gl_state_disable_texture_2d(jni);
    } else {
        glDisable(GL_TEXTURE_2D);
    }
}

// Disabling forgets everything, the bed included.
void on_module_state_changed(void* raw_event) noexcept {
    const auto* ev = static_cast<const events::ModuleStateChangedEvent*>(raw_event);
    if (ev->module != get_bed_tracker_module()) {
        return;
    }
    s_reset_requested.store(false);
    s_waiting_for_spawn.store(false);
    s_scan_at.store(0.0);
    reset_game_state();
    if (s_world != nullptr && ev->ctx != nullptr && ev->ctx->jni != nullptr) {
        ev->ctx->jni->env->DeleteGlobalRef(s_world);
        s_world = nullptr;
    }
}

void render_settings(gui::ClickGui* gui, gui::GuiRenderer* renderer) noexcept {
    gui::widgets::render_section_header(gui, renderer, "Alerts");
    s_alerts.render(gui, renderer);
    s_alert_range.render(gui, renderer);
    s_alert_pearl.render(gui, renderer);
    s_alert_frequency.render(gui, renderer);
    s_sound.render(gui, renderer);
    // Changing the style or the volume plays the new sound once, as a preview.
    const int previous_style = s_sound_style.value;
    const float previous_volume = s_sound_volume.value;
    s_sound_style.render(gui, renderer);
    s_sound_volume.render(gui, renderer);
    if (s_sound_style.value != previous_style) {
        play_alert_sound(1.0f);
    }
    if (s_sound_volume.value != previous_volume) {
        s_volume_preview_at = time::now_seconds() + 0.35; // Once the slider settles.
    }
    if (s_volume_preview_at != 0.0 && time::now_seconds() >= s_volume_preview_at) {
        s_volume_preview_at = 0.0;
        play_alert_sound(1.0f);
    }
    gui::widgets::render_section_header(gui, renderer, "Command");
    s_macro.render(gui, renderer);
    s_macro_range.render(gui, renderer);
    s_macro_pearl.render(gui, renderer);
    s_macro_command.render(gui, renderer);
    s_macro_delay.render(gui, renderer);
    gui::widgets::render_section_header(gui, renderer, "HUD");
    s_hud.render(gui, renderer);
    s_hud_players.render(gui, renderer);
    s_hud_corner.render(gui, renderer);
    s_hud_scale.render(gui, renderer);
}

void visit_config(config::ConfigArchive* ar) noexcept {
    s_alerts.visit(ar, "alerts");
    s_alert_range.visit(ar, "alert_range");
    s_alert_pearl.visit(ar, "alert_on_pearl");
    s_alert_frequency.visit(ar, "alert_frequency");
    s_sound.visit(ar, "sound");
    s_sound_style.visit(ar, "sound_style");
    s_sound_volume.visit(ar, "sound_volume");
    s_macro.visit(ar, "macro");
    s_macro_range.visit(ar, "macro_range");
    s_macro_pearl.visit(ar, "macro_on_pearl");
    s_macro_command.visit(ar, "macro_command");
    s_macro_delay.visit(ar, "macro_delay");
    s_hud.visit(ar, "hud");
    s_hud_players.visit(ar, "hud_players");
    s_hud_corner.visit(ar, "hud_corner");
    s_hud_scale.visit(ar, "hud_scale");
}

events::Module create_module() noexcept {
    events::Module mod{};
    mod.name = "Bed Tracker";
    mod.description = "Warns you about enemies near your bed.";
    mod.category = events::ModuleCategory::Utility;
    mod.events[events::kEventIncomingPacket] = {&on_incoming_packet, 500, 0};
    mod.events[events::kEventModuleStateChanged] = {&on_module_state_changed, 0, 0};
    mod.events[events::kEventPostLivingUpdate] = {&on_post_living_update, 0, 0};
    mod.events[events::kEventRenderWorld2DProj] = {&on_render_world_2d, -300, 0};
    mod.render_settings = &render_settings;
    mod.visit_config = &visit_config;
    return mod;
}

} // namespace

events::Module* get_bed_tracker_module() noexcept {
    static events::Module s_module = create_module();
    return &s_module;
}

bool bed_tracker_get_bed(events::GameContext* ctx, minecraft::Vec3i* out_bed) noexcept {
    if (!s_has_bed || s_bed_destroyed || s_world == nullptr ||
        ctx->jni->env->IsSameObject(s_world, ctx->world) == JNI_FALSE) {
        return false;
    }
    *out_bed = s_bed;
    return true;
}

bool find_nearest_bed(events::GameContext* ctx, const minecraft::Vec3i& center, int radius,
                      minecraft::Vec3i* out_bed) noexcept {
    // Reads the raw block arrays of the chunk sections around `center` (one JNI round-trip per
    // section) instead of asking the world for each block: a radius of 25 is 132,651 blocks, and
    // the per-block lookups (several JNI calls each) froze the game for a noticeable moment.
    events::JniContext* jni = ctx->jni;
    JNIEnv* env = jni->env;
    const bool legacy = minecraft::is_version_1_7_10(jni); // 8-bit ids instead of 16-bit states.
    const int min_y = std::max(0, center.y - radius);
    const int max_y = std::min(255, center.y + radius);
    if (min_y > max_y) {
        return false;
    }

    bool found = false;
    int best_distance = 0;
    for (int chunk_x = (center.x - radius) >> 4; chunk_x <= (center.x + radius) >> 4; ++chunk_x) {
        for (int chunk_z = (center.z - radius) >> 4; chunk_z <= (center.z + radius) >> 4; ++chunk_z) {
            // One local frame per chunk keeps the JNI local reference table small.
            if (env->PushLocalFrame(16) != 0) {
                env->ExceptionClear();
                return found;
            }
            jobject chunk = minecraft::world_get_chunk_from_chunk_coords(jni, ctx->world, chunk_x, chunk_z);
            jobjectArray storages = (chunk != nullptr) ? minecraft::chunk_get_storage_arrays(jni, chunk) : nullptr;
            if (env->ExceptionCheck() != JNI_FALSE) {
                env->ExceptionClear();
                storages = nullptr;
            }
            for (int section = min_y >> 4; storages != nullptr && section <= (max_y >> 4); ++section) {
                jobject storage = env->GetObjectArrayElement(storages, section);
                if (storage == nullptr) {
                    continue; // Empty section: only air.
                }
                auto data = static_cast<jarray>(minecraft::extended_block_storage_get_data(jni, storage));
                if (data != nullptr) {
                    // No JNI call is allowed until the array is released.
                    void* raw = env->GetPrimitiveArrayCritical(data, nullptr);
                    if (raw != nullptr) {
                        for (int i = 0; i < 4096; ++i) {
                            const int id = legacy ? static_cast<const uint8_t*>(raw)[i]
                                                  : (static_cast<const uint16_t*>(raw)[i] >> 4);
                            if (id != kBedBlockId) {
                                continue;
                            }
                            const int x = (chunk_x << 4) + (i & 15);
                            const int y = (section << 4) + (i >> 8);
                            const int z = (chunk_z << 4) + ((i >> 4) & 15);
                            const int dx = x - center.x, dy = y - center.y, dz = z - center.z;
                            if (std::abs(dx) > radius || y < min_y || y > max_y || std::abs(dz) > radius) {
                                continue;
                            }
                            const int distance = dx * dx + dy * dy + dz * dz;
                            if (!found || distance < best_distance) {
                                found = true;
                                best_distance = distance;
                                *out_bed = {x, y, z};
                            }
                        }
                        env->ReleasePrimitiveArrayCritical(data, raw, JNI_ABORT);
                    }
                    env->DeleteLocalRef(data);
                }
                env->DeleteLocalRef(storage);
            }
            env->PopLocalFrame(nullptr);
        }
    }
    return found;
}

} // namespace slinky::modules
