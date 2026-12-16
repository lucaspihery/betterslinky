#include "modules/visual/outline.hpp"

#include <cstdio>
#include <glad/glad.h>

#include "config/settings.hpp"
#include "gui/widgets.hpp"
#include "minecraft/game_helpers.hpp"
#include "minecraft/mc_wrappers.hpp"
#include "modules/module_interop.hpp"

namespace slinky::modules {

namespace {

constexpr const char* kModeOptions[1] = {"Modern"};

config::ModeSetting s_mode{
    {}, "Mode", 1, 0, kModeOptions, 0, 0, false
};
config::ColorSetting s_color{"Color", {0.8f, 0.3f, 0.9f}, {0.0f, 0.0f, 0.0f}};
config::FloatSetting s_thickness{
    {}, "Thickness", "%0.0f", 1.0f, 0.0f, 1.0f, 10.0f, 4.0f, 0.0f
};
config::FloatSetting s_intensity{
    {}, "Intensity", "%0.2f", 0.05f, 0.0f, 0.25f, 3.0f, 1.50f, 0.0f
};
config::BoolSetting s_occluded_only{{}, "Occluded only", false, false};
config::BoolSetting s_ignore_friends{{}, "Ignore friends", false, false};
config::BoolSetting s_hide_in_inventory{{}, "Hide in inventory", true, false};

bool s_in_gui = false;

// ---------------------------------------------------------------------------
// Silhouette glow renderer
//
// 1. Every outlined player is re-rendered into an offscreen mask (white where
//    the entity covers the screen, transparent elsewhere).
// 2. After the world pass, the mask is blurred (separable gaussian) and
//    composited onto Minecraft's framebuffer. Pixels inside the silhouette are
//    discarded, so only a crisp edge line plus a soft halo around the entity
//    is drawn; the entity itself keeps its normal look.
// ---------------------------------------------------------------------------

constexpr int kMaxBlurRadius = 16; // must match the shader loop bound

GLuint s_mask_fbo = 0;
GLuint s_mask_tex = 0;
GLuint s_depth_fbo = 0;
GLuint s_depth_tex = 0;
GLenum s_mask_depth_format = 0;
GLuint s_blur_fbo[2] = {0, 0};
GLuint s_blur_tex[2] = {0, 0};
GLsizei s_blur_w = 0;
GLsizei s_blur_h = 0;
GLsizei s_target_w = 0;
GLsizei s_target_h = 0;

GLuint s_silhouette_prog = 0;
GLuint s_blur_prog = 0;
GLuint s_composite_prog = 0;

bool s_gl_ready = false;
bool s_gl_failed = false;
bool s_depth_copy_failed = false;
bool s_depth_copy_verified = false;
bool s_mask_has_content = false;
bool s_in_mask_pass = false;

constexpr const char* kSilhouetteVs = R"(#version 120
void main() {
    gl_Position = ftransform();
    gl_TexCoord[0] = gl_TextureMatrix[0] * gl_MultiTexCoord0;
})";

constexpr const char* kSilhouetteFs = R"(#version 120
uniform sampler2D u_tex;
uniform sampler2D u_depth;
uniform vec2 u_screen;
uniform float u_occluded_only;
void main() {
    if (texture2D(u_tex, gl_TexCoord[0].st).a < 0.1) {
        discard;
    }
    // Occlusion is tested here rather than with glDepthFunc: layer renderers
    // (enchant glint, etc.) reset the depth func through GlStateManager.
    if (u_occluded_only > 0.5) {
        float scene = texture2D(u_depth, gl_FragCoord.xy / u_screen).r;
        if (gl_FragCoord.z <= scene + 0.00001) {
            discard;
        }
    }
    gl_FragColor = vec4(1.0);
})";

constexpr const char* kFullscreenVs = R"(#version 120
varying vec2 v_uv;
void main() {
    v_uv = gl_Vertex.xy * 0.5 + 0.5;
    gl_Position = vec4(gl_Vertex.xy, 0.0, 1.0);
})";

// One separable gaussian pass. u_step is the UV offset between taps
// (horizontal or vertical). Runs at half resolution.
constexpr const char* kBlurFs = R"(#version 120
uniform sampler2D u_src;
uniform vec2 u_step;
uniform float u_radius;
varying vec2 v_uv;
void main() {
    int r = int(u_radius + 0.5);
    float sigma = max(u_radius * 0.5, 0.5);
    float k = -1.0 / (2.0 * sigma * sigma);
    float sum = 0.0;
    float norm = 0.0;
    for (int i = -16; i <= 16; ++i) {
        if (i < -r) continue;
        if (i > r) break;
        float fi = float(i);
        float w = exp(fi * fi * k);
        sum += texture2D(u_src, v_uv + u_step * fi).a * w;
        norm += w;
    }
    gl_FragColor = vec4(sum / norm);
})";

// Edge detection + composite at full resolution. The silhouette interior is
// discarded so the entity is never filled.
constexpr const char* kCompositeFs = R"(#version 120
uniform sampler2D u_mask;
uniform sampler2D u_blur;
uniform vec2 u_texel;
uniform vec3 u_color;
uniform float u_intensity;
varying vec2 v_uv;
void main() {
    if (texture2D(u_mask, v_uv).a > 0.5) {
        discard;
    }

    float glow = clamp(texture2D(u_blur, v_uv).a * u_intensity * 1.4, 0.0, 1.0);

    // Crisp contour: any silhouette pixel within ~1.5px of this one.
    float edge = 0.0;
    for (int x = -1; x <= 1; ++x) {
        for (int y = -1; y <= 1; ++y) {
            vec2 off = vec2(float(x), float(y)) * u_texel * 1.5;
            edge = max(edge, texture2D(u_mask, v_uv + off).a);
        }
    }
    edge = clamp(edge * min(u_intensity + 0.25, 1.0), 0.0, 1.0);

    float alpha = max(edge, glow);
    if (alpha <= 0.003) {
        discard;
    }
    vec3 color = mix(u_color, vec3(1.0), edge * 0.25);
    gl_FragColor = vec4(color, alpha);
})";

struct UniformLocations {
    GLint sil_screen = -1;
    GLint sil_occluded = -1;
    GLint blur_step = -1;
    GLint blur_radius = -1;
    GLint comp_texel = -1;
    GLint comp_color = -1;
    GLint comp_intensity = -1;
};
UniformLocations s_loc;

GLuint compile_shader(GLenum type, const char* src) noexcept {
    GLuint shader = glCreateShader(type);
    if (shader == 0) {
        return 0;
    }
    glShaderSource(shader, 1, &src, nullptr);
    glCompileShader(shader);
    GLint ok = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (ok != GL_TRUE) {
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

GLuint link_program(const char* vs_src, const char* fs_src) noexcept {
    const GLuint vs = compile_shader(GL_VERTEX_SHADER, vs_src);
    const GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fs_src);
    if (vs == 0 || fs == 0) {
        if (vs != 0) glDeleteShader(vs);
        if (fs != 0) glDeleteShader(fs);
        return 0;
    }
    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = GL_FALSE;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (ok != GL_TRUE) {
        glDeleteProgram(prog);
        return 0;
    }
    return prog;
}

void drain_gl_errors() noexcept {
    for (int i = 0; i < 16 && glGetError() != GL_NO_ERROR; ++i) {
    }
}

bool ensure_programs() noexcept {
    if (s_gl_ready) {
        return true;
    }
    if (s_gl_failed) {
        return false;
    }
    if (!GLAD_GL_VERSION_3_0) {
        s_gl_failed = true;
        return false;
    }

    GLint prev_prog = 0;
    glGetIntegerv(GL_CURRENT_PROGRAM, &prev_prog);

    s_silhouette_prog = link_program(kSilhouetteVs, kSilhouetteFs);
    s_blur_prog = link_program(kFullscreenVs, kBlurFs);
    s_composite_prog = link_program(kFullscreenVs, kCompositeFs);
    if (s_silhouette_prog == 0 || s_blur_prog == 0 || s_composite_prog == 0) {
        s_gl_failed = true;
        return false;
    }

    glUseProgram(s_silhouette_prog);
    glUniform1i(glGetUniformLocation(s_silhouette_prog, "u_tex"), 0);
    glUniform1i(glGetUniformLocation(s_silhouette_prog, "u_depth"), 2);
    glUseProgram(s_blur_prog);
    glUniform1i(glGetUniformLocation(s_blur_prog, "u_src"), 0);
    glUseProgram(s_composite_prog);
    glUniform1i(glGetUniformLocation(s_composite_prog, "u_mask"), 0);
    glUniform1i(glGetUniformLocation(s_composite_prog, "u_blur"), 1);
    glUseProgram(static_cast<GLuint>(prev_prog));

    s_loc.sil_screen = glGetUniformLocation(s_silhouette_prog, "u_screen");
    s_loc.sil_occluded = glGetUniformLocation(s_silhouette_prog, "u_occluded_only");
    s_loc.blur_step = glGetUniformLocation(s_blur_prog, "u_step");
    s_loc.blur_radius = glGetUniformLocation(s_blur_prog, "u_radius");
    s_loc.comp_texel = glGetUniformLocation(s_composite_prog, "u_texel");
    s_loc.comp_color = glGetUniformLocation(s_composite_prog, "u_color");
    s_loc.comp_intensity = glGetUniformLocation(s_composite_prog, "u_intensity");

    s_gl_ready = true;
    return true;
}

GLuint create_color_texture(GLsizei w, GLsizei h) noexcept {
    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    return tex;
}

void destroy_targets() noexcept {
    if (s_mask_fbo != 0) glDeleteFramebuffers(1, &s_mask_fbo);
    for (int i = 0; i < 2; ++i) {
        if (s_blur_fbo[i] != 0) glDeleteFramebuffers(1, &s_blur_fbo[i]);
        if (s_blur_tex[i] != 0) glDeleteTextures(1, &s_blur_tex[i]);
        s_blur_fbo[i] = s_blur_tex[i] = 0;
    }
    if (s_mask_tex != 0) glDeleteTextures(1, &s_mask_tex);
    if (s_depth_fbo != 0) glDeleteFramebuffers(1, &s_depth_fbo);
    if (s_depth_tex != 0) glDeleteTextures(1, &s_depth_tex);
    s_mask_fbo = s_mask_tex = 0;
    s_depth_fbo = s_depth_tex = 0;
    s_target_w = s_target_h = 0;
    s_blur_w = s_blur_h = 0;
    s_mask_depth_format = 0;
}

// Depth format of the framebuffer Minecraft is rendering into, so the depth
// blit used by "Occluded only" has matching formats.
GLenum query_depth_format(GLint game_fbo) noexcept {
    if (game_fbo == 0) {
        return GL_DEPTH24_STENCIL8;
    }
    GLint type = GL_NONE;
    glGetFramebufferAttachmentParameteriv(
        GL_DRAW_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
        GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &type);
    if (type == GL_RENDERBUFFER) {
        GLint name = 0;
        glGetFramebufferAttachmentParameteriv(
            GL_DRAW_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
            GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &name);
        GLint prev_rb = 0;
        glGetIntegerv(GL_RENDERBUFFER_BINDING, &prev_rb);
        glBindRenderbuffer(GL_RENDERBUFFER, static_cast<GLuint>(name));
        GLint fmt = 0;
        glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_INTERNAL_FORMAT, &fmt);
        glBindRenderbuffer(GL_RENDERBUFFER, static_cast<GLuint>(prev_rb));
        if (fmt != 0) {
            return static_cast<GLenum>(fmt);
        }
    }
    return GL_DEPTH_COMPONENT24;
}

// Must be called with the game's framebuffer bound. Leaves GL_TEXTURE_2D
// binding on the active unit and framebuffer bindings to the caller to restore.
bool ensure_targets(GLsizei w, GLsizei h, GLint game_fbo) noexcept {
    const GLenum depth_format = query_depth_format(game_fbo);
    if (s_mask_fbo != 0 && w == s_target_w && h == s_target_h &&
        depth_format == s_mask_depth_format) {
        return true;
    }
    destroy_targets();

    // The halo is soft, so it is blurred at half resolution (4x fewer pixels).
    const GLsizei bw = w > 1 ? w / 2 : 1;
    const GLsizei bh = h > 1 ? h / 2 : 1;
    s_mask_tex = create_color_texture(w, h);
    s_blur_tex[0] = create_color_texture(bw, bh);
    s_blur_tex[1] = create_color_texture(bw, bh);

    // Depth texture with the game's depth format, filled by a blit so the
    // silhouette shader can compare against the scene depth.
    const bool packed = depth_format == GL_DEPTH24_STENCIL8 || depth_format == GL_DEPTH32F_STENCIL8;
    const bool is_float = depth_format == GL_DEPTH_COMPONENT32F || depth_format == GL_DEPTH32F_STENCIL8;
    GLenum depth_type = GL_UNSIGNED_INT;
    if (depth_format == GL_DEPTH24_STENCIL8) depth_type = GL_UNSIGNED_INT_24_8;
    else if (depth_format == GL_DEPTH32F_STENCIL8) depth_type = GL_FLOAT_32_UNSIGNED_INT_24_8_REV;
    else if (is_float) depth_type = GL_FLOAT;
    glGenTextures(1, &s_depth_tex);
    glBindTexture(GL_TEXTURE_2D, s_depth_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_NONE);
    glTexParameteri(GL_TEXTURE_2D, GL_DEPTH_TEXTURE_MODE, GL_LUMINANCE);
    glTexImage2D(
        GL_TEXTURE_2D, 0, static_cast<GLint>(depth_format), w, h, 0,
        packed ? GL_DEPTH_STENCIL : GL_DEPTH_COMPONENT, depth_type, nullptr);

    glGenFramebuffers(1, &s_depth_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, s_depth_fbo);
    glFramebufferTexture2D(
        GL_FRAMEBUFFER, packed ? GL_DEPTH_STENCIL_ATTACHMENT : GL_DEPTH_ATTACHMENT,
        GL_TEXTURE_2D, s_depth_tex, 0);
    glDrawBuffer(GL_NONE);
    glReadBuffer(GL_NONE);
    s_depth_copy_failed = glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE;
    s_depth_copy_verified = false;

    glGenFramebuffers(1, &s_mask_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, s_mask_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_mask_tex, 0);
    bool ok = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;

    for (int i = 0; i < 2; ++i) {
        glGenFramebuffers(1, &s_blur_fbo[i]);
        glBindFramebuffer(GL_FRAMEBUFFER, s_blur_fbo[i]);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_blur_tex[i], 0);
        ok = ok && glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    }

    if (!ok) {
        destroy_targets();
        s_gl_failed = true;
        return false;
    }

    s_target_w = w;
    s_target_h = h;
    s_blur_w = bw;
    s_blur_h = bh;
    s_mask_depth_format = depth_format;
    s_mask_has_content = false;
    return true;
}

// Halo radius in half-resolution pixels. Scaled with the screen height so the
// halo looks the same at 1080p and 4K.
float blur_radius_px() noexcept {
    float r = s_thickness.value * 1.25f * (static_cast<float>(s_target_h) / 1080.0f);
    if (r < 1.0f) r = 1.0f;
    if (r > static_cast<float>(kMaxBlurRadius)) r = static_cast<float>(kMaxBlurRadius);
    return r;
}

void draw_fullscreen_quad() noexcept {
    glBegin(GL_QUADS);
    glVertex2f(-1.0f, -1.0f);
    glVertex2f(1.0f, -1.0f);
    glVertex2f(1.0f, 1.0f);
    glVertex2f(-1.0f, 1.0f);
    glEnd();
}

void composite_glow() noexcept {
    if (!s_mask_has_content) {
        return;
    }
    s_mask_has_content = false;
    if (!s_gl_ready || s_mask_fbo == 0) {
        return;
    }

    GLint prev_draw_fbo = 0;
    GLint prev_read_fbo = 0;
    GLint prev_viewport[4]{};
    GLint prev_prog = 0;
    GLint prev_active_tex = 0;
    GLint prev_tex0 = 0;
    GLint prev_tex1 = 0;
    GLint prev_blend_src = 0;
    GLint prev_blend_dst = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prev_draw_fbo);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prev_read_fbo);
    glGetIntegerv(GL_VIEWPORT, prev_viewport);
    glGetIntegerv(GL_CURRENT_PROGRAM, &prev_prog);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prev_active_tex);
    glGetIntegerv(GL_BLEND_SRC, &prev_blend_src);
    glGetIntegerv(GL_BLEND_DST, &prev_blend_dst);
    const GLboolean prev_blend = glIsEnabled(GL_BLEND);
    const GLboolean prev_depth = glIsEnabled(GL_DEPTH_TEST);
    const GLboolean prev_cull = glIsEnabled(GL_CULL_FACE);
    const GLboolean prev_alpha = glIsEnabled(GL_ALPHA_TEST);
    glActiveTexture(GL_TEXTURE1);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex1);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex0);

    const float radius = blur_radius_px();

    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_ALPHA_TEST);
    glDisable(GL_BLEND);
    glActiveTexture(GL_TEXTURE0);

    // Pass 1: horizontal blur, full-res mask -> half-res blur[0].
    glBindFramebuffer(GL_FRAMEBUFFER, s_blur_fbo[0]);
    glViewport(0, 0, s_blur_w, s_blur_h);
    glUseProgram(s_blur_prog);
    glUniform1f(s_loc.blur_radius, radius);
    glUniform2f(s_loc.blur_step, 1.0f / static_cast<float>(s_blur_w), 0.0f);
    glBindTexture(GL_TEXTURE_2D, s_mask_tex);
    draw_fullscreen_quad();

    // Pass 2: vertical blur, blur[0] -> blur[1].
    glBindFramebuffer(GL_FRAMEBUFFER, s_blur_fbo[1]);
    glUniform2f(s_loc.blur_step, 0.0f, 1.0f / static_cast<float>(s_blur_h));
    glBindTexture(GL_TEXTURE_2D, s_blur_tex[0]);
    draw_fullscreen_quad();

    // Pass 3: contour + upsampled halo, composited onto the game framebuffer.
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(prev_draw_fbo));
    glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(prev_read_fbo));
    glViewport(prev_viewport[0], prev_viewport[1], prev_viewport[2], prev_viewport[3]);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glUseProgram(s_composite_prog);
    glUniform2f(
        s_loc.comp_texel,
        1.0f / static_cast<float>(s_target_w),
        1.0f / static_cast<float>(s_target_h));
    glUniform3f(s_loc.comp_color, s_color.value.r, s_color.value.g, s_color.value.b);
    glUniform1f(s_loc.comp_intensity, s_intensity.value);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, s_blur_tex[1]);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, s_mask_tex);
    draw_fullscreen_quad();

    // Restore everything we touched.
    glUseProgram(static_cast<GLuint>(prev_prog));
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prev_tex1));
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prev_tex0));
    glActiveTexture(static_cast<GLenum>(prev_active_tex));
    glBlendFunc(static_cast<GLenum>(prev_blend_src), static_cast<GLenum>(prev_blend_dst));
    if (prev_blend) glEnable(GL_BLEND); else glDisable(GL_BLEND);
    if (prev_depth) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
    if (prev_cull) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);
    if (prev_alpha) glEnable(GL_ALPHA_TEST); else glDisable(GL_ALPHA_TEST);
}

void on_render_world_3d(void* raw_event) noexcept {
    (void)raw_event;
    composite_glow();
}

void on_game_tick(void* raw_event) noexcept {
    if (!s_hide_in_inventory.value) {
        s_in_gui = false;
        return;
    }
    events::GameContext* ctx = static_cast<events::ContextEvent*>(raw_event)->ctx;
    s_in_gui = !ctx->in_game_focus;
}

void render_settings(gui::ClickGui* gui, gui::GuiRenderer* renderer) noexcept {
    gui::widgets::render_section_header(gui, renderer, "Outline");
    s_mode.render(gui, renderer);
    s_color.render(gui, renderer);
    s_thickness.render(gui, renderer);
    s_intensity.render(gui, renderer);
    gui::widgets::render_section_header(gui, renderer, "Filters");
    s_occluded_only.render(gui, renderer);
    s_ignore_friends.render(gui, renderer);
    s_hide_in_inventory.render(gui, renderer);
}

void visit_config(config::ConfigArchive* ar) noexcept {
    s_mode.visit(ar, "mode");
    s_color.visit(ar, "color");
    s_thickness.visit(ar, "thickness");
    s_intensity.visit(ar, "intensity");
    s_occluded_only.visit(ar, "occluded_only");
    s_ignore_friends.visit(ar, "ignore_friends");
    s_hide_in_inventory.visit(ar, "hide_in_inventory");
}

int format_hud_tag(char* out_buf) noexcept {
    return std::snprintf(out_buf, 32, "%s", kModeOptions[s_mode.value]);
}

events::Module create_module() noexcept {
    events::Module mod{};
    mod.name = "Outline";
    mod.description = "Draws a glowing contour around players.";
    mod.category = events::ModuleCategory::Visual;
    mod.events[events::kEventGameTick] = {&on_game_tick, 0};
    mod.events[events::kEventRenderWorld3D] = {&on_render_world_3d, 0};
    mod.render_settings = &render_settings;
    mod.visit_config = &visit_config;
    mod.format_hud_tag = &format_hud_tag;
    return mod;
}

} // namespace

void outline_render_living_model(
    events::JniContext* jni,
    jobject renderer,
    jobject entity,
    double x,
    double y,
    double z,
    float entity_yaw,
    float partial_ticks) noexcept
{
    if (!get_outline_module()->enabled) {
        return;
    }

    if (s_in_gui) {
        return;
    }

    const uint32_t exclude_mask = s_ignore_friends.value
        ? minecraft::kPlayerTagExcludedMask
        : minecraft::kPlayerTagBot;

    if (minecraft::player_has_tag_flags(jni, entity, exclude_mask)) {
        return;
    }

    // Inventory / GUI previews use an orthographic projection; the glow is
    // composited in the world pass only, so skip those.
    GLfloat projection[16];
    glGetFloatv(GL_PROJECTION_MATRIX, projection);
    if (projection[15] == 1.0f && projection[11] == 0.0f) {
        return;
    }

    if (!ensure_programs()) {
        return;
    }

    GLint prev_draw_fbo = 0;
    GLint prev_read_fbo = 0;
    GLint viewport[4]{};
    GLint prev_tex = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prev_draw_fbo);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prev_read_fbo);
    glGetIntegerv(GL_VIEWPORT, viewport);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);

    const GLsizei w = viewport[0] + viewport[2];
    const GLsizei h = viewport[1] + viewport[3];
    if (w <= 0 || h <= 0) {
        return;
    }
    // Per-frame setup, done for the first outlined player of the frame.
    if (!s_mask_has_content) {
        const bool targets_ok = ensure_targets(w, h, prev_draw_fbo);
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prev_tex));
        if (!targets_ok) {
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(prev_draw_fbo));
            glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(prev_read_fbo));
            return;
        }

        GLfloat prev_clear[4]{};
        glGetFloatv(GL_COLOR_CLEAR_VALUE, prev_clear);
        glBindFramebuffer(GL_FRAMEBUFFER, s_mask_fbo);
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glClearColor(prev_clear[0], prev_clear[1], prev_clear[2], prev_clear[3]);
        s_mask_has_content = true;

        // "Occluded only": snapshot the scene depth once per frame, before any
        // player is drawn (the mask pass runs before each player's real
        // render), so players never occlude themselves. The GL error check
        // stalls the pipeline, so it only runs on the first copy.
        if (s_occluded_only.value && !s_depth_copy_failed) {
            if (!s_depth_copy_verified) {
                drain_gl_errors();
            }
            glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(prev_draw_fbo));
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, s_depth_fbo);
            glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_DEPTH_BUFFER_BIT, GL_NEAREST);
            if (!s_depth_copy_verified) {
                s_depth_copy_failed = glGetError() != GL_NO_ERROR;
                s_depth_copy_verified = true;
            }
        }
    } else if (w != s_target_w || h != s_target_h) {
        return;
    }
    const bool use_depth = s_occluded_only.value && !s_depth_copy_failed && s_depth_copy_verified;
    glBindFramebuffer(GL_FRAMEBUFFER, s_mask_fbo);

    GLint prev_prog = 0;
    GLint prev_active_tex = 0;
    GLint prev_tex2 = 0;
    GLboolean prev_depth_mask = GL_TRUE;
    glGetIntegerv(GL_CURRENT_PROGRAM, &prev_prog);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prev_active_tex);
    glGetBooleanv(GL_DEPTH_WRITEMASK, &prev_depth_mask);
    const GLboolean prev_depth_test = glIsEnabled(GL_DEPTH_TEST);

    glActiveTexture(GL_TEXTURE2);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex2);
    glBindTexture(GL_TEXTURE_2D, use_depth ? s_depth_tex : 0);
    glActiveTexture(static_cast<GLenum>(prev_active_tex));

    // Raw GL calls bypass GlStateManager tracking so the entity renderer's
    // internal GlStateManager calls become no-ops and our state sticks.
    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_FALSE);
    glUseProgram(s_silhouette_prog);
    glUniform2f(s_loc.sil_screen, static_cast<float>(w), static_cast<float>(h));
    glUniform1f(s_loc.sil_occluded, use_depth ? 1.0f : 0.0f);

    s_in_mask_pass = true;
    minecraft::renderer_living_do_render_super(
        jni, renderer, entity, x, y, z, entity_yaw, partial_ticks);
    s_in_mask_pass = false;

    glUseProgram(static_cast<GLuint>(prev_prog));
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prev_tex2));
    glActiveTexture(static_cast<GLenum>(prev_active_tex));
    glDepthMask(prev_depth_mask);
    if (prev_depth_test) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);

    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(prev_draw_fbo));
    glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(prev_read_fbo));
}

bool outline_is_mask_pass() noexcept {
    return s_in_mask_pass;
}

events::Module* get_outline_module() noexcept {
    static events::Module s_module = create_module();
    return &s_module;
}

} // namespace slinky::modules
