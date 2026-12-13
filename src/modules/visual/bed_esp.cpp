#include "modules/visual/bed_esp.hpp"

#include <algorithm>
#include <cstdint>
#include <vector>
#include <glad/glad.h>

#include "config/settings.hpp"
#include "gui/widgets.hpp"
#include "minecraft/game_helpers.hpp"
#include "minecraft/mc_wrappers.hpp"
#include "modules/module_interop.hpp"
#include "util/math.hpp"

// Port of OpenMyau-Plus' BedESP: a box over every loaded bed, and over the obsidian protecting it.
namespace slinky::modules {

namespace {

constexpr int kBedBlockId = 26;
constexpr int kObsidianBlockId = 49;
constexpr int kBedHeadBit = 8;             // 1.8 bed metadata: set on the head half.
constexpr int kChunksPerTick = 16;         // Loaded chunks searched each tick, in turn.
constexpr float kDefaultHeight = 0.5625f;  // Height of a bed.

constexpr const char* kHeightModes[] = {"Default", "Full"};
constexpr const char* kColorModes[] = {"Custom", "GUI accent"};

config::ModeSetting s_mode{{}, "Mode", 2, 0, kHeightModes, 0, 0, false, {}};
config::ModeSetting s_color_mode{{}, "Color mode", 2, 0, kColorModes, 0, 0, false, {}};
config::ColorSetting s_color{"Color", {1.0f, 0.33f, 0.33f}, {1.0f, 0.33f, 0.33f}};
config::FloatSetting s_opacity{{}, "Opacity", "%.0f%%", 1.0f, 0.0f, 0.0f, 100.0f, 25.0f, 25.0f};
config::BoolSetting s_outline{{}, "Outline", false, false, {}};
config::BoolSetting s_obsidian{{}, "Obsidian", true, true, {}};

// One bed block found in a chunk. `meta` is only known on 1.8.9.
struct BedBlock {
    minecraft::Vec3i pos{};
    int meta = 0;
};

struct Box {
    minecraft::Vec3i min{}; // Lowest block covered.
    minecraft::Vec3i max{}; // Highest block covered.
    bool obsidian = false;
};

std::vector<BedBlock> s_bed_blocks;
std::vector<Box> s_boxes;
int s_next_chunk = 0;

bool same_block(const minecraft::Vec3i& a, const minecraft::Vec3i& b) noexcept {
    return a.x == b.x && a.y == b.y && a.z == b.z;
}

Box make_box(const minecraft::Vec3i& a, const minecraft::Vec3i& b, bool obsidian) noexcept {
    return {{std::min(a.x, b.x), std::min(a.y, b.y), std::min(a.z, b.z)},
            {std::max(a.x, b.x), std::max(a.y, b.y), std::max(a.z, b.z)},
            obsidian};
}

// Replaces what is known about one chunk with the bed blocks it holds now.
void scan_chunk(events::JniContext* jni, jobject chunk) {
    JNIEnv* env = jni->env;
    const int chunk_x = minecraft::chunk_get_x(jni, chunk);
    const int chunk_z = minecraft::chunk_get_z(jni, chunk);
    std::erase_if(s_bed_blocks, [&](const BedBlock& bed) {
        return (bed.pos.x >> 4) == chunk_x && (bed.pos.z >> 4) == chunk_z;
    });

    const bool legacy = minecraft::is_version_1_7_10(jni); // 8-bit ids instead of 16-bit states.
    jobjectArray storages = minecraft::chunk_get_storage_arrays(jni, chunk);
    if (storages == nullptr) {
        return;
    }
    for (int section = 0; section < 16; ++section) {
        jobject storage = env->GetObjectArrayElement(storages, section);
        if (storage == nullptr) {
            continue;
        }
        auto data = static_cast<jarray>(minecraft::extended_block_storage_get_data(jni, storage));
        if (data != nullptr) {
            // No JNI call is allowed until the array is released.
            void* raw = env->GetPrimitiveArrayCritical(data, nullptr);
            if (raw != nullptr) {
                for (int i = 0; i < 4096; ++i) {
                    int id = 0;
                    int meta = 0;
                    if (legacy) {
                        id = static_cast<const uint8_t*>(raw)[i];
                    } else {
                        const uint16_t state = static_cast<const uint16_t*>(raw)[i];
                        id = state >> 4;
                        meta = state & 0xF;
                    }
                    if (id == kBedBlockId) {
                        s_bed_blocks.push_back({{(chunk_x << 4) + (i & 15),
                                                 (section << 4) + (i >> 8),
                                                 (chunk_z << 4) + ((i >> 4) & 15)},
                                                meta});
                    }
                }
                env->ReleasePrimitiveArrayCritical(data, raw, JNI_ABORT);
            }
            env->DeleteLocalRef(data);
        }
        env->DeleteLocalRef(storage);
    }
}

void scan_chunks(events::GameContext* ctx, int budget) {
    events::JniContext* jni = ctx->jni;
    JNIEnv* env = jni->env;
    jobject provider = minecraft::world_get_chunk_provider_client(jni, ctx->world);
    if (provider == nullptr) {
        return;
    }
    jobject chunks = minecraft::chunk_provider_get_chunk_listing(jni, provider);
    const int count = minecraft::java_list_size(jni, chunks);
    for (int n = 0; n < std::min(budget, count); ++n) {
        if (s_next_chunk >= count) {
            s_next_chunk = 0;
        }
        if (env->PushLocalFrame(32) != 0) {
            return;
        }
        jobject chunk = minecraft::java_list_get(jni, chunks, s_next_chunk++);
        if (chunk != nullptr) {
            scan_chunk(jni, chunk);
        }
        env->PopLocalFrame(nullptr);
    }
}

// Rebuilds the boxes to draw from the known bed blocks, forgetting the broken or unloaded ones.
void rebuild_boxes(events::GameContext* ctx) {
    s_boxes.clear();
    if (s_bed_blocks.empty()) {
        return;
    }
    events::JniContext* jni = ctx->jni;
    JNIEnv* env = jni->env;
    const bool legacy = minecraft::is_version_1_7_10(jni);
    jobject mutable_pos = legacy ? nullptr : minecraft::block_pos_new(jni, 0, 0, 0);
    const auto block_id = [&](const minecraft::Vec3i& p) {
        jobject block = minecraft::world_get_block_mutable_pos(jni, ctx->world, mutable_pos, p.x, p.y, p.z);
        const int id = minecraft::block_get_id(jni, block);
        env->DeleteLocalRef(block);
        return id;
    };
    std::erase_if(s_bed_blocks, [&](const BedBlock& bed) { return block_id(bed.pos) != kBedBlockId; });

    std::vector<bool> used(s_bed_blocks.size(), false);
    for (size_t i = 0; i < s_bed_blocks.size(); ++i) {
        const BedBlock& first = s_bed_blocks[i];
        if (used[i] || (!legacy && (first.meta & kBedHeadBit) == 0)) {
            continue;
        }
        // The other half: behind the head on 1.8.9 (facing 0 south, 1 west, 2 north, 3 east),
        // any free horizontal neighbor on 1.7.10, where the metadata is not read.
        constexpr int kFacingX[4] = {0, -1, 0, 1};
        constexpr int kFacingZ[4] = {1, 0, -1, 0};
        for (size_t j = 0; j < s_bed_blocks.size(); ++j) {
            if (j == i || used[j]) {
                continue;
            }
            const minecraft::Vec3i a = first.pos;
            const minecraft::Vec3i b = s_bed_blocks[j].pos;
            const int dx = a.x - b.x;
            const int dz = a.z - b.z;
            const bool paired = a.y == b.y &&
                (legacy ? dx * dx + dz * dz == 1
                        : dx == kFacingX[first.meta & 3] && dz == kFacingZ[first.meta & 3]);
            if (!paired) {
                continue;
            }
            used[i] = used[j] = true;
            s_boxes.push_back(make_box(a, b, false));

            if (s_obsidian.value) {
                // Above and on the four sides; two matching blocks are merged into one box.
                constexpr minecraft::Vec3i kSides[5] = {{0, 1, 0}, {0, 0, -1}, {1, 0, 0}, {0, 0, 1}, {-1, 0, 0}};
                for (const minecraft::Vec3i& side : kSides) {
                    const minecraft::Vec3i next_a{a.x + side.x, a.y + side.y, a.z + side.z};
                    const minecraft::Vec3i next_b{b.x + side.x, b.y + side.y, b.z + side.z};
                    const bool a_obsidian = !same_block(next_a, b) && block_id(next_a) == kObsidianBlockId;
                    const bool b_obsidian = !same_block(next_b, a) && block_id(next_b) == kObsidianBlockId;
                    if (a_obsidian || b_obsidian) {
                        s_boxes.push_back(make_box(a_obsidian ? next_a : next_b,
                                                   b_obsidian ? next_b : next_a, true));
                    }
                }
            }
            break;
        }
    }
}

void on_post_living_update(void* raw_event) noexcept {
    events::GameContext* ctx = static_cast<events::ContextEvent*>(raw_event)->ctx;
    if (ctx->world == nullptr) {
        s_bed_blocks.clear();
        s_boxes.clear();
        return;
    }
    scan_chunks(ctx, kChunksPerTick);
    rebuild_boxes(ctx);
}

void on_module_state_changed(void* raw_event) noexcept {
    const auto* ev = static_cast<const events::ModuleStateChangedEvent*>(raw_event);
    if (ev->module != get_bed_esp_module()) {
        return;
    }
    s_bed_blocks.clear();
    s_boxes.clear();
    s_next_chunk = 0;
    if (ev->enabled && ev->ctx != nullptr && ev->ctx->world != nullptr) {
        scan_chunks(ev->ctx, 100000); // Everything at once so beds show immediately.
    }
}

void on_render_world_3d(void* raw_event) noexcept {
    if (s_boxes.empty()) {
        return;
    }
    const auto* ev = static_cast<const events::RenderWorld3DEvent*>(raw_event);
    const math::Color3f bed_color = (s_color_mode.value == 1) ? gui_get_accent_color() : s_color.value;
    const math::Color3f obsidian_color{170.0f / 255.0f, 0.0f, 170.0f / 255.0f};
    const float alpha = s_opacity.value / 100.0f;

    minecraft::gl_bind_unit_cube_vertices();
    glLineWidth(1.5f);
    for (const Box& box : s_boxes) {
        const math::Color3f& color = box.obsidian ? obsidian_color : bed_color;
        const double height = (!box.obsidian && s_mode.value == 0) ? kDefaultHeight : 1.0;
        const double half_x = (box.max.x - box.min.x + 1) * 0.5;
        const double half_y = (box.max.y - box.min.y + height) * 0.5;
        const double half_z = (box.max.z - box.min.z + 1) * 0.5;

        glPushMatrix();
        glTranslated(box.min.x + half_x - ev->render_pos.x,
                     box.min.y + half_y - ev->render_pos.y,
                     box.min.z + half_z - ev->render_pos.z);
        glScaled(half_x, half_y, half_z); // The unit cube spans -1..1.
        glColor4f(color.r, color.g, color.b, alpha);
        minecraft::gl_draw_unit_cube_filled();
        if (s_outline.value) {
            glColor4f(color.r, color.g, color.b, 1.0f);
            minecraft::gl_draw_unit_cube_outline();
        }
        glPopMatrix();
    }
    minecraft::gl_unbind_vertex_array();
}

void render_settings(gui::ClickGui* gui, gui::GuiRenderer* renderer) noexcept {
    gui::widgets::render_section_header(gui, renderer, "Main");
    s_mode.render(gui, renderer);
    s_obsidian.render(gui, renderer);
    gui::widgets::render_section_header(gui, renderer, "Customization");
    s_color_mode.render(gui, renderer);
    if (s_color_mode.value == 0) {
        s_color.render(gui, renderer);
    }
    s_opacity.render(gui, renderer);
    s_outline.render(gui, renderer);
}

void visit_config(config::ConfigArchive* ar) noexcept {
    s_mode.visit(ar, "mode");
    s_obsidian.visit(ar, "obsidian");
    s_color_mode.visit(ar, "color_mode");
    s_color.visit(ar, "color");
    s_opacity.visit(ar, "opacity");
    s_outline.visit(ar, "outline");
}

events::Module create_module() noexcept {
    events::Module mod{};
    mod.name = "Bed ESP";
    mod.description = "Highlights beds.";
    mod.category = events::ModuleCategory::Visual;
    mod.events[events::kEventModuleStateChanged] = {&on_module_state_changed, 0, 0};
    mod.events[events::kEventPostLivingUpdate] = {&on_post_living_update, 0, 0};
    mod.events[events::kEventRenderWorld3D] = {&on_render_world_3d, -200, 0};
    mod.render_settings = &render_settings;
    mod.visit_config = &visit_config;
    return mod;
}

} // namespace

events::Module* get_bed_esp_module() noexcept {
    static events::Module s_module = create_module();
    return &s_module;
}

} // namespace slinky::modules
