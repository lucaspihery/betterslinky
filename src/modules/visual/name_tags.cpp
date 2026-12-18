#include "modules/visual/name_tags.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <glad/glad.h>

#include "config/settings.hpp"
#include "gui/widgets.hpp"
#include "minecraft/game_helpers.hpp"
#include "minecraft/mc_wrappers.hpp"
#include "modules/module_interop.hpp"
#include "util/containers.hpp"
#include "util/math.hpp"

namespace slinky::modules {

namespace {

constexpr size_t kMaxCachedNameTags = 100;
constexpr size_t kEquipmentSlotCount = 5;
constexpr int32_t kMaxParsedEnchants = 25;
constexpr int32_t kMaxDisplayedEnchants = 4;

// Below these on-screen sizes (in pixels) a part of the tag cannot be made out, so it is not drawn.
constexpr float kMinTextPixels = 1.0f;        // name text height
constexpr float kMinItemPixels = 3.0f;        // equipment icon size
constexpr float kMinEnchantTextPixels = 2.0f; // enchantment label height
// Enchantment labels: drawn above each item, at this scale, one line every kEnchantLineUnits.
constexpr float kEnchantScale = 0.75f;
constexpr float kEnchantLineUnits = 7.0f;
// Highest point of a tag above its anchor, in tag units: items at -32, enchantment labels above them.
constexpr float kTagTopUnits = 32.0f + kEnchantLineUnits * kMaxDisplayedEnchants + 2.0f;

// Protection-type enchantments (Protection, Fire, Blast, Projectile), shown in a colour by level.
bool is_protection_enchant(int16_t id) noexcept {
    return id >= 0 && id <= 4 && id != 2; // 2 is Feather Falling
}

int32_t protection_level_color(int32_t level) noexcept {
    if (level >= 4) return static_cast<int32_t>(0xFF55FFFFu); // aqua
    if (level == 3) return static_cast<int32_t>(0xFF55FF55u); // green
    if (level == 2) return static_cast<int32_t>(0xFFFFFF55u); // yellow
    return static_cast<int32_t>(0xFFFF5555u);                 // red
}

constexpr const char* kHealthFormatOptions[2] = {
    "HP (0-20)",
    "Hearts (0.0-10.0)",
};

// Enchantment short display names indexed by enchantment ID 0..62 (@ 0x18016FDF0)
constexpr const char* kEnchantShortNames[63] = {
    "Pr", "FP", "FF", "BP", "PP", "Re", "AA", "Th",
    "DS", nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
    "Sh", "Sm", "BA", "Kn", "FA", "Lo", nullptr, nullptr,
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
    "Ef", "ST", "Un", "Fo", nullptr, nullptr, nullptr, nullptr,
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
    "Po", "Pu", "Fl", "In", nullptr, nullptr, nullptr, nullptr,
    nullptr, nullptr, nullptr, nullptr, nullptr, "LS", "Lu",
};

// Enchantment sort priority indexed by enchantment ID 0..62 (@ 0x180170040)
constexpr int32_t kEnchantSortOrder[63] = {
    0, 3, 1, 4, 3, 4, 3, 2, 2, 0, 0, 0, 0, 0, 0, 0,
    0, 4, 4, 1, 1, 3, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 1, 2, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1,
};

struct EnchantEntry {
    int16_t id = 0;
    int16_t level = 0;
};

struct EquipmentSlotCache {
    bool has_item = false;
    uint8_t protection_label = 0; // 1 + index of the protection label in enchant_labels, 0 if none
    uint8_t protection_level = 0;
    uint8_t pad = 0;
    int32_t enchant_count = 0;
    jstring* enchant_labels = nullptr;
};
static_assert(sizeof(EquipmentSlotCache) == 16, "EquipmentSlotCache must be 16 bytes");

// 160-byte cached player nametag entry (@ 0x180319B00)
struct CachedNameTag {
    math::Vec3d prev_pos{};                          // +0x00
    math::Vec3d pos{};                               // +0x18
    jobject entity_ref = nullptr;                    // +0x30 (JNI GlobalRef)
    jstring tag_text = nullptr;                      // +0x38 (JNI GlobalRef)
    int32_t tag_width = 0;                           // +0x40
    float prev_dist = 0.0f;                          // +0x44
    float dist = 0.0f;                               // +0x48
    int32_t equipped_count = 0;                      // +0x4C
    EquipmentSlotCache slots[kEquipmentSlotCount]{}; // +0x50..+0x9F
};
static_assert(sizeof(CachedNameTag) == 0xA0, "CachedNameTag must be 160 bytes");

config::FloatSetting s_range{
    {}, "Range", "%0.0f blocks", 0.0f, 0.0f, 20.0f, 300.0f, 150.0f, 0.0f
};
config::FloatSetting s_scale{
    {}, "Scale", "%0.0f %%", 0.0f, 100.0f, 0.5f, 3.0f, 2.0f, 0.0f
};
config::BoolSetting s_show_own_name_tag{{}, "Show own name tag", false, false};
config::BoolSetting s_use_display_name{{}, "Use display name format", true, false};
config::BoolSetting s_distance_scaling{{}, "Distance scaling", false, false};
config::BoolSetting s_background{{}, "Text background", true, false};
config::BoolSetting s_text_shadow{{}, "Text shadow", false, false};
config::BoolSetting s_show_health{{}, "Health", false, false};
config::ModeSetting s_health_fmt{
    {}, "Health format", 2, 0, kHealthFormatOptions, 0, 0, false
};
config::BoolSetting s_show_distance{{}, "Distance", false, false};
config::BoolSetting s_show_server_score{{}, "Server hearts", true, true};
config::BoolSetting s_show_equipment{{}, "Equipment", false, false};
config::BoolSetting s_show_enchants{{}, "Enchantments", false, false};

size_t s_nametag_count = 0;                   // qword_180319AF0
CachedNameTag s_nametags[kMaxCachedNameTags]{}; // unk_180319B00
jobject s_render_item = nullptr;              // qword_18031D980

// The score the server shows under player names (usually their health), read with the game's own
// accessors. Names for 1.8.9: obfuscated (vanilla, Lunar), MCP and SRG.
struct ScoreboardNames {
    const char* world_scoreboard[2];     // World.getScoreboard
    const char* objective_in_slot[2];    // Scoreboard.getObjectiveInDisplaySlot
    const char* value_from_objective[2]; // Scoreboard.getValueFromObjective
    const char* score_points[2];         // Score.getScorePoints
    const char* objective_label[2];      // ScoreObjective.getDisplayName
};
#define SB "Lnet/minecraft/scoreboard/"
constexpr ScoreboardNames kScoreboardNames[] = {
    {{"Z", "()Lauo;"}, {"a", "(I)Lauk;"}, {"c", "(Ljava/lang/String;Lauk;)Laum;"}, {"c", "()I"},
     {"d", "()Ljava/lang/String;"}},
    {{"getScoreboard", "()" SB "Scoreboard;"},
     {"getObjectiveInDisplaySlot", "(I)" SB "ScoreObjective;"},
     {"getValueFromObjective", "(Ljava/lang/String;" SB "ScoreObjective;)" SB "Score;"},
     {"getScorePoints", "()I"},
     {"getDisplayName", "()Ljava/lang/String;"}},
    {{"func_96441_U", "()" SB "Scoreboard;"},
     {"func_96539_a", "(I)" SB "ScoreObjective;"},
     {"func_96529_a", "(Ljava/lang/String;" SB "ScoreObjective;)" SB "Score;"},
     {"func_96652_c", "()I"},
     {"func_96678_d", "()Ljava/lang/String;"}},
};
#undef SB
constexpr jint kBelowNameSlot = 2;

// Method IDs for the server score, each looked up once. Looking them up for every player on every
// tick cost a lot: each candidate name that does not exist throws a NoSuchMethodError in the JVM.
// Each ID is looked up on the class of the object the game returns, so the class names never matter.
struct ScoreboardMethods {
    const ScoreboardNames* names = nullptr;
    bool failed = false; // a method was not found: stop trying until the module is turned off
    jmethodID get_scoreboard = nullptr;
    jmethodID objective_in_slot = nullptr;
    jmethodID value_from_objective = nullptr;
    jmethodID score_points = nullptr;
    jmethodID objective_label = nullptr;
};
ScoreboardMethods s_sb_methods{};

// Looks a method up on `object`'s class, once; false (and gives up for good) when it is missing.
bool ensure_method(JNIEnv* env, jobject object, const char* const (&method)[2], jmethodID* id) noexcept {
    if (*id != nullptr) {
        return true;
    }
    jclass cls = env->GetObjectClass(object);
    *id = (cls != nullptr) ? env->GetMethodID(cls, method[0], method[1]) : nullptr;
    if (cls != nullptr) {
        env->DeleteLocalRef(cls);
    }
    if (*id == nullptr) {
        env->ExceptionClear();
        s_sb_methods.failed = true;
        return false;
    }
    return true;
}

// The scoreboard and its below-name objective, read once per tick instead of once per player.
// Both are local refs in the caller's frame; false when the server shows nothing under names.
bool below_name_objective(JNIEnv* env, jobject world, jobject* out_scoreboard, jobject* out_objective) noexcept {
    ScoreboardMethods& m = s_sb_methods;
    if (m.failed) {
        return false;
    }
    if (m.names == nullptr) {
        jclass world_cls = env->GetObjectClass(world);
        for (const ScoreboardNames& candidate : kScoreboardNames) {
            m.get_scoreboard = env->GetMethodID(world_cls, candidate.world_scoreboard[0],
                                                candidate.world_scoreboard[1]);
            if (m.get_scoreboard != nullptr) {
                m.names = &candidate;
                break;
            }
            env->ExceptionClear();
        }
        env->DeleteLocalRef(world_cls);
        if (m.names == nullptr) {
            m.failed = true;
            return false;
        }
    }
    jobject scoreboard = env->CallObjectMethod(world, m.get_scoreboard);
    if (env->ExceptionCheck() != JNI_FALSE) {
        env->ExceptionClear();
        return false;
    }
    if (scoreboard == nullptr ||
        !ensure_method(env, scoreboard, m.names->objective_in_slot, &m.objective_in_slot) ||
        !ensure_method(env, scoreboard, m.names->value_from_objective, &m.value_from_objective)) {
        return false;
    }
    jobject objective = env->CallObjectMethod(scoreboard, m.objective_in_slot, kBelowNameSlot);
    if (env->ExceptionCheck() != JNI_FALSE) {
        env->ExceptionClear();
        return false;
    }
    if (objective == nullptr || !ensure_method(env, objective, m.names->objective_label, &m.objective_label)) {
        return false;
    }
    *out_scoreboard = scoreboard;
    *out_objective = objective;
    return true;
}

// Reads the objective's label once per tick into `out`; false on failure.
bool read_objective_label(JNIEnv* env, jobject objective, char* out, size_t out_size) noexcept {
    auto label = static_cast<jstring>(env->CallObjectMethod(objective, s_sb_methods.objective_label));
    if (env->ExceptionCheck() != JNI_FALSE) {
        env->ExceptionClear();
        return false;
    }
    const char* chars = (label != nullptr) ? env->GetStringUTFChars(label, nullptr) : nullptr;
    std::snprintf(out, out_size, "%s", chars != nullptr ? chars : "");
    if (chars != nullptr) {
        env->ReleaseStringUTFChars(label, chars);
    }
    if (label != nullptr) {
        env->DeleteLocalRef(label);
    }
    return true;
}

// Writes "<points> <label>" for `player` into `out`; false when the server shows nothing there.
bool read_server_score(events::JniContext* jni, jobject scoreboard, jobject objective, const char* label,
                       jobject player, char* out, size_t out_size) noexcept {
    JNIEnv* env = jni->env;
    ScoreboardMethods& m = s_sb_methods;
    jstring name = minecraft::entity_get_name(jni, player);
    if (name == nullptr || env->ExceptionCheck() != JNI_FALSE) {
        env->ExceptionClear();
        return false;
    }
    jobject score = env->CallObjectMethod(scoreboard, m.value_from_objective, name, objective);
    env->DeleteLocalRef(name);
    if (env->ExceptionCheck() != JNI_FALSE) {
        env->ExceptionClear();
        return false;
    }
    if (score == nullptr) {
        return false;
    }
    bool found = false;
    if (ensure_method(env, score, m.names->score_points, &m.score_points)) {
        const jint points = env->CallIntMethod(score, m.score_points);
        if (env->ExceptionCheck() != JNI_FALSE) {
            env->ExceptionClear();
        } else {
            std::snprintf(out, out_size, "%d %s", static_cast<int>(points), label);
            found = true;
        }
    }
    env->DeleteLocalRef(score);
    return found;
}

// Matches sub_18005EC00
void clear_cached_nametags(events::JniContext* jni) noexcept {
    if (s_nametag_count != 0 && jni != nullptr && jni->env != nullptr) {
        JNIEnv* env = jni->env;
        for (size_t i = 0; i < s_nametag_count; ++i) {
            CachedNameTag& entry = s_nametags[i];
            if (entry.tag_text != nullptr) {
                env->DeleteGlobalRef(entry.tag_text);
                entry.tag_text = nullptr;
            }
            if (entry.entity_ref != nullptr) {
                env->DeleteGlobalRef(entry.entity_ref);
                entry.entity_ref = nullptr;
            }
            for (size_t s = 0; s < kEquipmentSlotCount; ++s) {
                EquipmentSlotCache& slot = entry.slots[s];
                if (slot.enchant_labels != nullptr) {
                    for (int32_t k = 0; k < slot.enchant_count; ++k) {
                        if (slot.enchant_labels[k] != nullptr) {
                            env->DeleteGlobalRef(slot.enchant_labels[k]);
                        }
                    }
                    std::free(slot.enchant_labels);
                    slot.enchant_labels = nullptr;
                }
                slot.enchant_count = 0;
                slot.protection_label = 0;
            }
        }
    }
    s_nametag_count = 0;
}

// Matches sub_18005EE40
int compare_nametags_by_dist(const void* a, const void* b) noexcept {
    const auto* na = static_cast<const CachedNameTag*>(a);
    const auto* nb = static_cast<const CachedNameTag*>(b);
    return static_cast<int>(nb->dist - na->dist);
}

// Matches sub_18005EE60
int compare_enchant_entries(const void* a, const void* b) noexcept {
    const auto* ea = static_cast<const EnchantEntry*>(a);
    const auto* eb = static_cast<const EnchantEntry*>(b);
    // Protection (any kind) always comes first, so it is the top label and never cut off.
    const bool pa = is_protection_enchant(ea->id);
    const bool pb = is_protection_enchant(eb->id);
    if (pa != pb) {
        return pa ? -1 : 1;
    }
    const int32_t by_order = kEnchantSortOrder[ea->id] - kEnchantSortOrder[eb->id];
    return by_order != 0 ? by_order : ea->id - eb->id;
}

// Matches sub_18005D5E0
void on_module_state_changed(void* raw_event) noexcept {
    const auto* ev = static_cast<const events::ModuleStateChangedEvent*>(raw_event);
    if (!ev->enabled && ev->module == get_name_tags_module()) {
        events::JniContext* jni = (ev->ctx != nullptr) ? ev->ctx->jni : nullptr;
        clear_cached_nametags(jni);
        s_sb_methods = ScoreboardMethods{};
        if (s_render_item != nullptr && jni != nullptr && jni->env != nullptr) {
            jni->env->DeleteGlobalRef(s_render_item);
            s_render_item = nullptr;
        }
    }
}

// Matches sub_18005D650
void on_render_world_2d(void* raw_event) noexcept {
    if (s_nametag_count == 0 || s_render_item == nullptr) {
        return;
    }

    const auto* ev = static_cast<const events::RenderWorld2DProjEvent*>(raw_event);
    events::GameContext* ctx = ev->ctx;

    jobject render_manager = minecraft::mc_get_render_manager(ctx->jni, ctx->minecraft);
    jobject font_renderer = minecraft::render_manager_get_font_renderer(ctx->jni, render_manager);
    jobject texture_manager = minecraft::mc_get_texture_manager(ctx->jni, ctx->minecraft);

    const float saved_z_level = minecraft::render_item_get_z_level(ctx->jni, s_render_item);
    minecraft::render_item_set_z_level(ctx->jni, s_render_item, -200.0f);

    jobject entity_renderer = minecraft::mc_get_entity_renderer(ctx->jni, ctx->minecraft);
    const float fov = minecraft::entity_renderer_get_fov_modifier(
        ctx->jni, entity_renderer, ev->partial_ticks);

    if (s_nametag_count > 0) {
        const float fov_factor = 180.0f / fov;
        const double partial = static_cast<double>(ev->partial_ticks);

        for (size_t i = 0; i < s_nametag_count; ++i) {
            const CachedNameTag& entry = s_nametags[i];
            math::Vec3d interp_pos = math::vec3_lerp(entry.prev_pos, entry.pos, partial);
            interp_pos.y += 2.2;
            const math::Vec3d rel_pos = math::vec3_sub(interp_pos, ev->render_pos);

            math::Vec2f screen{};
            float inv_w_half = 0.0f;
            if (!minecraft::project_world_to_screen_depth(ev, rel_pos, &screen, &inv_w_half)) {
                continue;
            }

            const float raw_dist_scale = inv_w_half * 10.0f;
            const float dist_scale = s_distance_scaling.value
                ? std::fmax(raw_dist_scale, 1.0f)
                : raw_dist_scale;
            const float final_scale = s_scale.value * fov_factor * dist_scale;

            // Text smaller than a pixel: nothing to see, skip the whole tag.
            if (final_scale * 8.0f < kMinTextPixels) {
                continue;
            }

            // Off screen: the projection only rejects what is behind the camera, so tags beside the
            // view were still drawn in full (text, items, enchantments) every frame.
            const float half_w = static_cast<float>(
                std::max(entry.tag_width / 2 + 4, entry.equipped_count * 8 + 2)) * final_scale;
            const float top = kTagTopUnits * final_scale;
            if (screen.x + half_w < 0.0f || screen.x - half_w > ev->viewport_size.x ||
                screen.y + 2.0f * final_scale < 0.0f || screen.y - top > ev->viewport_size.y) {
                continue;
            }

            // Items and enchantment labels too small to make out are not drawn: they are the costly part.
            const bool draw_items = s_show_equipment.value && final_scale * 16.0f >= kMinItemPixels;
            const bool draw_enchants = draw_items && s_show_enchants.value &&
                final_scale * 8.0f * kEnchantScale >= kMinEnchantTextPixels;

            glPushMatrix();
            glTranslatef(screen.x, screen.y, inv_w_half * 100.0f);
            glScalef(final_scale, final_scale, final_scale);

            const float left_x = static_cast<float>(static_cast<double>(-entry.tag_width) * 0.5 - 2.0);
            if (ev->is_hand_pass) {
                minecraft::gl_state_disable_depth(ctx->jni);
            } else {
                glDisable(GL_DEPTH_TEST);
            }

            if (s_background.value) {
                if (ev->is_hand_pass) {
                    minecraft::gl_state_disable_texture_2d(ctx->jni);
                    minecraft::gl_state_color(ctx->jni, 0.0f, 0.0f, 0.0f, 0.5f);
                } else {
                    glDisable(GL_TEXTURE_2D);
                    glColor4f(0.0f, 0.0f, 0.0f, 0.5f);
                }

                const float right_x = static_cast<float>(static_cast<double>(entry.tag_width) * 0.5 + 2.0);
                glBegin(GL_TRIANGLE_STRIP);
                glVertex2f(left_x, 0.0f);
                glVertex2f(right_x, 0.0f);
                glVertex2f(left_x, -12.0f);
                glVertex2f(right_x, -12.0f);
                glEnd();
            }

            if (ev->is_hand_pass) {
                minecraft::gl_state_enable_texture_2d(ctx->jni);
                minecraft::gl_state_color(ctx->jni, 1.0f, 1.0f, 1.0f, 1.0f);
            } else {
                glEnable(GL_TEXTURE_2D);
                glColor3f(1.0f, 1.0f, 1.0f);
            }

            minecraft::font_renderer_draw_string(
                ctx->jni,
                font_renderer,
                entry.tag_text,
                left_x + 2.0f,
                -10.0f,
                static_cast<int32_t>(0xFFFFFFFFu),
                s_text_shadow.value);

            if (draw_items) {
                if (ev->is_hand_pass) {
                    minecraft::gl_state_enable_depth(ctx->jni);
                } else {
                    glEnable(GL_DEPTH_TEST);
                }

                minecraft::render_helper_enable_item_lighting(ctx->jni);
                glScalef(1.0f, 1.0f, 0.001f);

                int32_t item_x = -(entry.equipped_count * 8);
                for (size_t s = 0; s < kEquipmentSlotCount; ++s) {
                    if (!entry.slots[s].has_item) {
                        continue;
                    }
                    jobject stack = minecraft::player_get_equipment_in_slot(
                        ctx->jni, entry.entity_ref, static_cast<int32_t>(s));
                    if (stack == nullptr) {
                        continue;
                    }
                    minecraft::render_item_into_gui(
                        ctx->jni, s_render_item, font_renderer, texture_manager, stack, item_x, -32);
                    minecraft::render_item_overlay_into_gui(
                        ctx->jni, s_render_item, font_renderer, texture_manager, stack, item_x, -32, nullptr);
                    item_x += 16;
                }

                minecraft::render_helper_disable_item_lighting(ctx->jni);
                if (ev->is_hand_pass) {
                    minecraft::gl_state_enable_blend(ctx->jni);
                    minecraft::gl_state_disable_alpha(ctx->jni);
                    minecraft::gl_state_blend_func(ctx->jni, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
                } else {
                    glEnable(GL_BLEND);
                    glDisable(GL_ALPHA_TEST);
                    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
                }

                glColor3f(1.0f, 1.0f, 1.0f);

                // Labels stacked above each item (they used to sit on top of the icon, at half
                // scale), on a dark backing, with the protection level coloured by its level.
                if (draw_enchants) {
                    // No depth test: the backing and its text share one depth and sit above the items.
                    if (ev->is_hand_pass) {
                        minecraft::gl_state_disable_depth(ctx->jni);
                    } else {
                        glDisable(GL_DEPTH_TEST);
                    }
                    glScalef(kEnchantScale, kEnchantScale, 1.0f);
                    const float inv = 1.0f / kEnchantScale;
                    int32_t base_x = -(entry.equipped_count * 8);
                    for (size_t s = 0; s < kEquipmentSlotCount; ++s) {
                        const EquipmentSlotCache& slot = entry.slots[s];
                        if (!slot.has_item) {
                            continue;
                        }
                        if (slot.enchant_labels != nullptr && slot.enchant_count > 0) {
                            const float x = static_cast<float>(base_x) * inv;
                            const float bottom = -33.0f * inv;
                            const float line = kEnchantLineUnits * inv;
                            const float top = bottom - line * static_cast<float>(slot.enchant_count);

                            if (ev->is_hand_pass) {
                                minecraft::gl_state_disable_texture_2d(ctx->jni);
                                minecraft::gl_state_color(ctx->jni, 0.0f, 0.0f, 0.0f, 0.55f);
                            } else {
                                glDisable(GL_TEXTURE_2D);
                                glColor4f(0.0f, 0.0f, 0.0f, 0.55f);
                            }
                            const float right = x + 16.0f * inv;
                            glBegin(GL_TRIANGLE_STRIP);
                            glVertex2f(x, bottom);
                            glVertex2f(right, bottom);
                            glVertex2f(x, top - 1.0f);
                            glVertex2f(right, top - 1.0f);
                            glEnd();
                            if (ev->is_hand_pass) {
                                minecraft::gl_state_enable_texture_2d(ctx->jni);
                                minecraft::gl_state_color(ctx->jni, 1.0f, 1.0f, 1.0f, 1.0f);
                            } else {
                                glEnable(GL_TEXTURE_2D);
                                glColor3f(1.0f, 1.0f, 1.0f);
                            }

                            float y = top;
                            for (int32_t k = 0; k < slot.enchant_count; ++k) {
                                const bool is_prot = slot.protection_label == k + 1;
                                const int32_t color = is_prot
                                    ? protection_level_color(slot.protection_level)
                                    : static_cast<int32_t>(0xFFDDDDDDu);
                                minecraft::font_renderer_draw_string(
                                    ctx->jni, font_renderer, slot.enchant_labels[k], x + 1.0f, y, color, true);
                                y += line;
                            }
                        }
                        base_x += 16;
                    }
                }
            }

            glPopMatrix();
        }
    }

    if (ev->is_hand_pass) {
        minecraft::gl_state_disable_texture_2d(ctx->jni);
        minecraft::gl_state_disable_depth(ctx->jni);
    } else {
        glDisable(GL_TEXTURE_2D);
        glDisable(GL_DEPTH_TEST);
    }

    minecraft::render_item_set_z_level(ctx->jni, s_render_item, saved_z_level);
}

// Matches sub_18005DE00
void on_post_living_update(void* raw_event) noexcept {
    events::GameContext* ctx = static_cast<events::ContextEvent*>(raw_event)->ctx;
    clear_cached_nametags(ctx->jni);
    if (ctx->world == nullptr) {
        return;
    }

    JNIEnv* env = ctx->jni->env;
    if (s_render_item == nullptr) {
        jobject ri = minecraft::is_version_1_7_10(ctx->jni)
            ? minecraft::render_item_new_1_7(ctx->jni)
            : minecraft::mc_get_render_item(ctx->jni, ctx->minecraft);
        if (ri != nullptr) {
            s_render_item = env->NewGlobalRef(ri);
        }
    }

    const math::Vec3d local_pos = minecraft::entity_get_position(ctx->jni, ctx->local_player);
    const math::Vec3d local_prev_pos = minecraft::entity_get_prev_position(ctx->jni, ctx->local_player);
    jobject player_list = minecraft::world_get_player_entities(ctx->jni, ctx->world);

    jobject render_manager = minecraft::mc_get_render_manager(ctx->jni, ctx->minecraft);
    jobject font_renderer = minecraft::render_manager_get_font_renderer(ctx->jni, render_manager);
    if (font_renderer == nullptr) {
        return;
    }

    jstring id_key = env->NewStringUTF("id");
    jstring lvl_key = env->NewStringUTF("lvl");
    if (id_key == nullptr || lvl_key == nullptr) {
        return;
    }

    // The server's below-name score: scoreboard, objective and label are the same for every player.
    jobject scoreboard = nullptr;
    jobject objective = nullptr;
    char score_label[40]{};
    const bool score_shown = s_show_server_score.value &&
        below_name_objective(env, ctx->world, &scoreboard, &objective) &&
        read_objective_label(env, objective, score_label, sizeof(score_label));

    char text_buf[192]{};
    char ench_buf[8]{};
    EnchantEntry temp_enchants[kMaxParsedEnchants]{};

    for (int32_t i = 0; i < minecraft::java_list_size(ctx->jni, player_list); ++i) {
        jobject entity = minecraft::java_list_get(ctx->jni, player_list, i);
        const bool is_self = env->IsSameObject(entity, ctx->local_player) != JNI_FALSE;
        if (is_self) {
            if (!s_show_own_name_tag.value) {
                continue;
            }
            jobject settings = minecraft::mc_get_game_settings(ctx->jni, ctx->minecraft);
            if (minecraft::settings_get_third_person_view(ctx->jni, settings) == 0) {
                continue;
            }
        }

        const uint16_t tags = minecraft::player_get_tag_flags(ctx->jni, entity);
        if ((tags & minecraft::kPlayerTagBot) != 0) {
            continue;
        }
        if (minecraft::entity_is_dead(ctx->jni, entity)) {
            continue;
        }

        math::Vec3d pos = minecraft::entity_get_position(ctx->jni, entity);
        const double dist_sq = math::vec3_dist_sq(pos, local_pos);
        if (dist_sq > static_cast<double>(s_range.value * s_range.value)) {
            continue;
        }

        char server_score[48]{};
        const bool has_server_score = score_shown &&
            read_server_score(ctx->jni, scoreboard, objective, score_label, entity, server_score,
                              sizeof(server_score));

        jstring base_jstr = nullptr;
        bool need_custom_string = true;
        if (s_use_display_name.value) {
            jobject comp = minecraft::entity_get_display_name(ctx->jni, entity);
            base_jstr = minecraft::chat_component_get_formatted_text(ctx->jni, comp);
            if (!s_show_health.value && !s_show_distance.value && !has_server_score) {
                need_custom_string = false;
            }
        } else {
            base_jstr = minecraft::entity_get_name(ctx->jni, entity);
        }

        if (need_custom_string && base_jstr != nullptr) {
            const int32_t utf_len = env->GetStringUTFLength(base_jstr);
            const int32_t copy_len = std::min<int32_t>(utf_len, 64);
            const char* utf_chars = env->GetStringUTFChars(base_jstr, nullptr);

            util::StringBuilder sb{};
            sb.init(text_buf, sizeof(text_buf));
            bool ok = (utf_chars != nullptr);

            if (ok && s_show_health.value) {
                float hp = math::clampf(0.0f, 999.0f, minecraft::living_get_health(ctx->jni, entity));
                float abs_amt = math::clampf(0.0f, 99.0f, minecraft::player_get_absorption_amount(ctx->jni, entity));

                char hp_color = (hp < 14.0f) ? 'e' : 'a';
                if (hp < 8.0f) {
                    hp_color = 'c';
                }

                const int decimals = (s_health_fmt.value == 1) ? 1 : 0;
                if (s_health_fmt.value == 1) {
                    hp *= 0.5f;
                    abs_amt *= 0.5f;
                }

                ok = sb.append_fmt("\xC2\xA7%c%.*f", hp_color, decimals, static_cast<double>(hp));
                if (ok && abs_amt > 0.0f) {
                    ok = sb.append_fmt("\xC2\xA7" "6+%.*f", decimals, static_cast<double>(abs_amt));
                }
                if (ok) {
                    ok = sb.append_str("\xE2\x9D\xA4\xC2\xA7r ");
                }
            }

            if (ok) {
                if (s_use_display_name.value) {
                    ok = sb.append_str(utf_chars);
                } else {
                    const char team_col =
                        ((tags & (minecraft::kPlayerTagFriend | minecraft::kPlayerTagTeammate)) == 0)
                            ? 'c'
                            : 'a';
                    ok = sb.append_str("\xC2\xA7") && sb.append_char(team_col);
                    for (int32_t c = 0; ok && c < copy_len;) {
                        if (static_cast<uint8_t>(utf_chars[c]) == 0xC2u) {
                            c += 3;
                        } else {
                            ok = sb.append_char(utf_chars[c]);
                            ++c;
                        }
                    }
                }
            }

            if (ok && s_show_distance.value && !env->IsSameObject(ctx->local_player, entity)) {
                const double dist = std::sqrt(dist_sq);
                char dist_col = (dist < 19.999999046325684) ? 'e' : 'a';
                if (dist < 9.999999523162842) {
                    dist_col = 'c';
                }
                ok = sb.append_fmt("\xC2\xA7r \xC2\xA7%c%.0fm", dist_col, dist);
            }

            if (ok && has_server_score) {
                ok = sb.append_fmt("\xC2\xA7r \xC2\xA7" "f%s", server_score);
            }

            if (utf_chars != nullptr) {
                env->ReleaseStringUTFChars(base_jstr, utf_chars);
            }

            if (ok && sb.terminate()) {
                base_jstr = env->NewStringUTF(text_buf);
            }
        }

        if (base_jstr == nullptr) {
            break;
        }

        jstring tag_global = static_cast<jstring>(env->NewGlobalRef(base_jstr));
        if (tag_global == nullptr) {
            break;
        }

        jobject entity_global = env->NewGlobalRef(entity);
        if (entity_global == nullptr) {
            env->DeleteGlobalRef(tag_global);
            break;
        }

        math::Vec3d prev_pos = minecraft::entity_get_prev_position(ctx->jni, entity);
        if (is_self && minecraft::is_version_1_7_10(ctx->jni)) {
            pos = math::vec3_sub_eye_height(pos);
            prev_pos = math::vec3_sub_eye_height(prev_pos);
        }

        CachedNameTag& dst = s_nametags[s_nametag_count++];
        dst.prev_pos = prev_pos;
        dst.pos = pos;
        dst.entity_ref = entity_global;
        dst.tag_text = tag_global;
        dst.dist = std::sqrt(static_cast<float>(dist_sq));
        dst.prev_dist = static_cast<float>(math::vec3_dist(local_prev_pos, prev_pos));
        dst.tag_width = minecraft::font_renderer_get_string_width(ctx->jni, font_renderer, tag_global);
        dst.equipped_count = 0;

        for (size_t s = 0; s < kEquipmentSlotCount; ++s) {
            jobject stack = minecraft::player_get_equipment_in_slot(
                ctx->jni, entity, static_cast<int32_t>(s));
            dst.slots[s].has_item = (stack != nullptr);
            dst.slots[s].enchant_count = 0;
            dst.slots[s].enchant_labels = nullptr;
            dst.slots[s].protection_label = 0;
            dst.slots[s].protection_level = 0;
            if (stack != nullptr) {
                ++dst.equipped_count;
            }
        }

        if (s_show_equipment.value && s_show_enchants.value) {
            for (size_t s = 0; s < kEquipmentSlotCount; ++s) {
                jobject stack = minecraft::player_get_equipment_in_slot(
                    ctx->jni, entity, static_cast<int32_t>(s));
                if (stack == nullptr) {
                    continue;
                }
                jobject tag_list = minecraft::item_stack_get_enchantment_tag_list(ctx->jni, stack);
                if (tag_list == nullptr) {
                    continue;
                }

                const int32_t raw_count = minecraft::nbt_tag_list_count(ctx->jni, tag_list);
                const int32_t scan_limit = std::min<int32_t>(raw_count, kMaxParsedEnchants);
                int32_t valid_count = 0;

                for (int32_t e = 0; e < scan_limit; ++e) {
                    jobject compound = minecraft::nbt_tag_list_get_compound_at(ctx->jni, tag_list, e);
                    const int16_t ench_id = minecraft::nbt_tag_compound_get_short(ctx->jni, compound, id_key);
                    if (static_cast<uint16_t>(ench_id) > 62u || kEnchantShortNames[ench_id] == nullptr) {
                        continue;
                    }

                    int16_t ench_lvl = minecraft::nbt_tag_compound_get_short(ctx->jni, compound, lvl_key);
                    if (ench_lvl <= 0) {
                        ench_lvl = 0;
                    } else if (ench_lvl >= 99) {
                        ench_lvl = 99;
                    }

                    temp_enchants[valid_count++] = {ench_id, ench_lvl};
                }

                if (valid_count <= 0) {
                    continue;
                }

                std::qsort(temp_enchants, static_cast<size_t>(valid_count), sizeof(EnchantEntry), &compare_enchant_entries);
                const int32_t display_count = std::min<int32_t>(valid_count, kMaxDisplayedEnchants);
                auto* labels = static_cast<jstring*>(
                    util::zero_alloc(static_cast<size_t>(display_count), sizeof(jstring)));
                dst.slots[s].enchant_labels = labels;
                if (labels == nullptr) {
                    break;
                }

                bool alloc_failed = false;
                for (int32_t e = 0; e < display_count; ++e) {
                    const uint16_t eid = static_cast<uint16_t>(temp_enchants[e].id);
                    const char* short_name = (eid <= 62u) ? kEnchantShortNames[eid] : nullptr;
                    std::snprintf(ench_buf, 6, "%s %d", short_name, static_cast<int>(temp_enchants[e].level));
                    jstring local_lbl = env->NewStringUTF(ench_buf);
                    if (local_lbl == nullptr) {
                        alloc_failed = true;
                        break;
                    }
                    jstring global_lbl = static_cast<jstring>(env->NewGlobalRef(local_lbl));
                    if (global_lbl == nullptr) {
                        alloc_failed = true;
                        break;
                    }
                    labels[e] = global_lbl;
                    ++dst.slots[s].enchant_count;
                    if (dst.slots[s].protection_label == 0 && is_protection_enchant(temp_enchants[e].id)) {
                        dst.slots[s].protection_label = static_cast<uint8_t>(e + 1);
                        dst.slots[s].protection_level = static_cast<uint8_t>(temp_enchants[e].level);
                    }
                }
                if (alloc_failed) {
                    break;
                }
            }
        }

        if (s_nametag_count == kMaxCachedNameTags) {
            break;
        }
    }

    std::qsort(s_nametags, s_nametag_count, sizeof(CachedNameTag), &compare_nametags_by_dist);
}

void render_settings(gui::ClickGui* gui, gui::GuiRenderer* renderer) noexcept {
    gui::widgets::render_section_header(gui, renderer, "Main");
    s_range.render(gui, renderer);
    s_scale.render(gui, renderer);
    s_show_own_name_tag.render(gui, renderer);
    s_use_display_name.render(gui, renderer);
    s_distance_scaling.render(gui, renderer);
    s_background.render(gui, renderer);
    s_text_shadow.render(gui, renderer);
    gui::widgets::render_section_header(gui, renderer, "Extra info");
    s_show_server_score.render(gui, renderer);
    s_show_health.render(gui, renderer);
    if (s_show_health.value) {
        s_health_fmt.render(gui, renderer);
    }
    s_show_distance.render(gui, renderer);
    s_show_equipment.render(gui, renderer);
    if (s_show_equipment.value) {
        s_show_enchants.render(gui, renderer);
    }
}

void visit_config(config::ConfigArchive* ar) noexcept {
    s_range.visit(ar, "range");
    s_scale.visit(ar, "scale");
    s_show_own_name_tag.visit(ar, "show_own_name_tag");
    s_use_display_name.visit(ar, "use_display_name");
    s_distance_scaling.visit(ar, "distance_scaling");
    s_background.visit(ar, "background");
    s_text_shadow.visit(ar, "text_shadow");
    s_show_health.visit(ar, "show_health");
    s_health_fmt.visit(ar, "health_fmt");
    s_show_distance.visit(ar, "show_distance");
    s_show_server_score.visit(ar, "show_server_score");
    s_show_equipment.visit(ar, "show_equipment");
    s_show_enchants.visit(ar, "show_enchants");
}

events::Module create_module() noexcept {
    events::Module mod{};
    mod.name = "Name Tags";
    mod.description = "Makes player name tags easier to see.";
    mod.category = events::ModuleCategory::Visual;
    mod.events[events::kEventModuleStateChanged] = {&on_module_state_changed, 0};
    mod.events[events::kEventRenderWorld2DProj] = {&on_render_world_2d, -1000};
    mod.events[events::kEventPostLivingUpdate] = {&on_post_living_update, 0};
    mod.render_settings = &render_settings;
    mod.visit_config = &visit_config;
    return mod;
}

} // namespace

// Matches sub_18005D570
bool nametags_can_render_vanilla_name(
    events::JniContext* jni,
    jobject renderer,
    jobject entity) noexcept {
    if (outline_is_mask_pass()) {
        return false;
    }
    if (get_name_tags_module()->enabled &&
        minecraft::as_entity_player(jni, entity) != nullptr &&
        !minecraft::player_has_tag_flags(jni, entity, minecraft::kPlayerTagBot)) {
        return false;
    }
    return minecraft::renderer_living_can_render_name(jni, renderer, entity);
}

events::Module* get_name_tags_module() noexcept {
    static events::Module s_module = create_module();
    return &s_module;
}

} // namespace slinky::modules
