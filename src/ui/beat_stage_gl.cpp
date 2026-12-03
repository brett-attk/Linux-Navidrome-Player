// BeatStage OpenGL renderer (default; --no-opengl-home-fx disables): GtkGLArea lifecycle,
// shaders, batching and per-effect geometry.
#include "ui/beat_stage.hpp"

#include "audio/beat_math.hpp"
#include "ui/beat_stage_internal.hpp"
#include "util/log.hpp"

#include <epoxy/gl.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace radio::ui {
using namespace beat_internal;

namespace {

// Hard cap per vertex batch. Procedural effects scale with the window, so
// fullscreen on a large display must not grow uploads without bound.
constexpr std::size_t kMaxBatchVerts = 96 * 1024;
// Consecutive frames with GL errors before giving up on OpenGL.
constexpr int kMaxGlErrorFrames = 30;
// GL error lines logged per GL session before going quiet.
constexpr unsigned kMaxGlErrorLines = 20;

// Shader sources carry no #version line; one of these is prepended for the
// context's API. The GLSL below is valid in both 3.30 core and ES 3.00.
constexpr const char* kGlHeader = "#version 330 core\n";
constexpr const char* kGlesHeader =
    "#version 300 es\nprecision highp float;\nprecision highp int;\n";

// Triangle mesh: soft discs (mode 0, uv = disc coords) and ribbons (mode 1,
// uv.x = across edge -1..1). Avoids gl_PointCoord (often broken under GtkGLArea).
constexpr const char* kGlVs = R"glsl(
layout(location = 0) in vec2 a_pos;
layout(location = 1) in vec2 a_uv;
layout(location = 2) in vec4 a_color;
uniform vec2 u_resolution;
out vec2 v_uv;
out vec4 v_color;
void main() {
  v_uv = a_uv;
  v_color = a_color;
  vec2 ndc = vec2(a_pos.x / u_resolution.x * 2.0 - 1.0,
                  1.0 - a_pos.y / u_resolution.y * 2.0);
  gl_Position = vec4(ndc, 0.0, 1.0);
}
)glsl";

constexpr const char* kGlFs = R"glsl(
in vec2 v_uv;
in vec4 v_color;
uniform int u_mode;
uniform float u_pulse;
uniform float u_effect_alpha;
out vec4 frag;
void main() {
  float fx = clamp(u_effect_alpha, 0.0, 1.0);
  if (u_mode == 0) {
    float d = length(v_uv);
    // Avoid discard (breaks MSAA / some Mesa GtkGLArea paths); fade instead.
    float mask = 1.0 - smoothstep(0.82, 1.0, d);
    float core = exp(-d * d * 7.5);
    float glow = exp(-d * d * 2.1);
    float rim = smoothstep(1.0, 0.72, d) * smoothstep(0.45, 0.82, d);
    float heat = 1.0 + core * (1.35 + u_pulse * 0.8);
    float alpha = v_color.a * (glow * 0.72 + core * 0.55 + rim * 0.2) * mask * fx;
    // Premultiply for stable compositing over the opaque backdrop.
    vec3 rgb = v_color.rgb * heat * alpha;
    frag = vec4(rgb, alpha);
  } else {
    float soft = 1.0 - abs(v_uv.x);
    soft = soft * soft * (0.65 + soft * 0.35);
    float alpha = v_color.a * soft * fx;
    float heat = 1.0 + soft * (0.35 + u_pulse * 0.45);
    vec3 rgb = v_color.rgb * heat * alpha;
    frag = vec4(rgb, alpha);
  }
}
)glsl";

constexpr const char* kGlBgVs = R"glsl(
out vec2 v_uv;
void main() {
  // Fullscreen triangle covering the NDC clip space.
  vec2 pos = vec2((gl_VertexID == 2) ? 3.0 : -1.0,
                  (gl_VertexID == 1) ? 3.0 : -1.0);
  gl_Position = vec4(pos, 0.0, 1.0);
  v_uv = pos * 0.5 + 0.5;
}
)glsl";

constexpr const char* kGlBgFs = R"glsl(
in vec2 v_uv;
uniform vec2 u_resolution;
uniform float u_time;
uniform float u_pulse;
uniform float u_hue;
uniform float u_spin;
out vec4 frag;

vec3 hue_rgb(float h, float s, float v) {
  h = fract(h);
  float c = v * s;
  float x = c * (1.0 - abs(mod(h * 6.0, 2.0) - 1.0));
  float m = v - c;
  vec3 rgb;
  if (h < 1.0/6.0) rgb = vec3(c, x, 0.0);
  else if (h < 2.0/6.0) rgb = vec3(x, c, 0.0);
  else if (h < 3.0/6.0) rgb = vec3(0.0, c, x);
  else if (h < 4.0/6.0) rgb = vec3(0.0, x, c);
  else if (h < 5.0/6.0) rgb = vec3(x, 0.0, c);
  else rgb = vec3(c, 0.0, x);
  return rgb + m;
}

void main() {
  vec2 uv = v_uv;
  float aspect = u_resolution.x / max(u_resolution.y, 1.0);
  vec2 p = (uv - 0.5) * vec2(aspect, 1.0);
  float ca = cos(u_spin * 0.35 + u_time * 0.12);
  float sa = sin(u_spin * 0.35 + u_time * 0.12);
  p = mat2(ca, -sa, sa, ca) * p;

  float d = length(p);
  vec2 b1 = vec2(cos(u_time * 0.7), sin(u_time * 0.55)) * 0.38;
  vec2 b2 = vec2(cos(u_time * 0.45 + 2.1), sin(u_time * 0.9 + 1.3)) * 0.42;
  vec2 b3 = vec2(cos(u_time * 1.1 + 4.0), sin(u_time * 0.35 + 0.7)) * 0.28;
  float blobs = 0.0;
  blobs += 0.62 * exp(-dot(p - b1, p - b1) * 7.5);
  blobs += 0.48 * exp(-dot(p - b2, p - b2) * 5.5);
  blobs += 0.40 * exp(-dot(p - b3, p - b3) * 9.0);
  blobs += 0.22 * exp(-d * d * 3.5);

  float vig = smoothstep(1.25, 0.15, d);
  float pulse = u_pulse;
  vec3 c_deep = hue_rgb(u_hue + 0.55, 0.55, 0.06 + pulse * 0.04);
  vec3 c_mid = hue_rgb(u_hue, 0.75, 0.14 + blobs * 0.22 + pulse * 0.10);
  vec3 c_hot = hue_rgb(u_hue + 0.12, 0.85, 0.28 + pulse * 0.18);
  vec3 col = mix(c_deep, c_mid, clamp(blobs * vig, 0.0, 1.0));
  col = mix(col, c_hot, clamp(blobs * blobs * (0.35 + pulse), 0.0, 0.85));
  col *= vig;

  // Soft radial spokes for depth without hard geometry.
  float spokes = abs(sin(atan(p.y, p.x) * 6.0 + u_time * 0.8 + u_spin));
  col += hue_rgb(u_hue + 0.2, 0.6, 0.15) * spokes * (1.0 - smoothstep(0.1, 0.95, d)) *
         (0.04 + pulse * 0.08);

  float n = fract(sin(dot(uv * u_resolution, vec2(12.9898, 78.233)) + u_time * 17.0) *
                  43758.5453);
  col += (n - 0.5) * (0.02 + pulse * 0.03);
  frag = vec4(max(col, vec3(0.0)), 1.0);
}
)glsl";

// Idle scene: a mirror ball spinning under a spotlight, throwing light spots
// around the room. One fullscreen pass (kGlBgVs); everything is procedural.
// Coordinates: units of the shorter side, origin at the centre, y up.
constexpr const char* kGlDiscoFs = R"glsl(
in vec2 v_uv;
uniform vec2 u_resolution;
uniform float u_time;
uniform float u_alpha;
out vec4 frag;

const float PI = 3.14159265;
const float TAU = 6.2831853;
const float SPIN_RATE = 0.32;  // ball turns once every ~20s
const float TILT = 0.28;       // top tipped toward the viewer
const float ROWS = 18.0;       // mirror tile rows, pole to pole

float hash12(vec2 p) {
  vec3 p3 = fract(vec3(p.xyx) * 0.1031);
  p3 += dot(p3, p3.yzx + 33.33);
  return fract((p3.x + p3.y) * p3.z);
}

vec3 rainbow(float h) {
  return clamp(abs(fract(h + vec3(0.0, 2.0 / 3.0, 1.0 / 3.0)) * 6.0 - 3.0) - 1.0,
               0.0, 1.0);
}

vec3 rot_x(vec3 v, float a) {
  float c = cos(a);
  float s = sin(a);
  return vec3(v.x, c * v.y - s * v.z, s * v.y + c * v.z);
}

vec3 rot_y(vec3 v, float a) {
  float c = cos(a);
  float s = sin(a);
  return vec3(c * v.x + s * v.z, v.y, -s * v.x + c * v.z);
}

// Reflected light spots on the walls. They ride a cylinder around the room
// and turn with the ball, so they sweep round and round.
vec3 wall_spots(vec2 p, float spin, float columns, float row_scale, float radius,
                float density, float seed, vec3 light) {
  vec2 g = vec2((p.x * 1.35 - spin) * columns / TAU, p.y * row_scale);
  vec2 id = floor(g);
  id.x = mod(id.x, columns);
  vec2 f = fract(g) - 0.5;
  float r1 = hash12(id + seed);
  if (r1 > density) {
    return vec3(0.0);
  }
  float r2 = hash12(id + seed + 41.7);
  float r3 = hash12(id + seed + 87.3);
  vec2 offset = (vec2(r2, r3) - 0.5) * 0.45;
  float d = length(f - offset);
  float size = radius * (0.65 + 0.7 * r2);
  float disc = 1.0 - smoothstep(size * 0.75, size, d);
  float halo = exp(-d * d / (size * size) * 3.0) * 0.25;
  float twinkle = 0.65 + 0.35 * sin(u_time * (1.5 + r3 * 3.0) + r1 * 40.0);
  vec3 tint = mix(light, rainbow(r1 * 7.0 + r3), 0.18);
  return tint * (disc + halo) * twinkle;
}

void main() {
  float unit = min(u_resolution.x, u_resolution.y);
  vec2 half_size = 0.5 * u_resolution / unit;
  vec2 p = (v_uv - 0.5) * u_resolution / unit;
  float px = 1.0 / unit;  // one pixel
  float spin = u_time * SPIN_RATE;

  vec2 ball = vec2(0.0, 0.07);
  float radius = 0.26;
  vec2 lamp = vec2(-half_size.x + 0.10, half_size.y - 0.07);
  vec3 light = mix(vec3(1.0, 0.93, 0.82), rainbow(u_time * 0.025), 0.22);
  vec3 to_lamp = normalize(vec3(lamp - ball, 0.55));

  // Dark room with a faint floor glow and vignette.
  vec3 col = mix(vec3(0.012, 0.010, 0.035), vec3(0.050, 0.028, 0.090),
                 smoothstep(-0.7, 0.6, p.y));
  float floor_y = (p.y + half_size.y) * 3.5;
  col += vec3(0.05, 0.03, 0.08) * exp(-floor_y * floor_y);
  col *= 1.0 - 0.35 * dot(p, p);

  // Sparkles thrown on the walls: a big layer and a fine, fainter one.
  vec3 spots = wall_spots(p, spin, 26.0, 3.6, 0.13, 0.55, 3.1, light) * 0.75;
  spots += wall_spots(p, spin, 40.0, 5.6, 0.11, 0.45, 19.7, light) * 0.40;
  col += spots;

  // Hazy spotlight cone from the lamp to the ball.
  vec2 axis = ball - lamp;
  float t = clamp(dot(p - lamp, axis) / dot(axis, axis), 0.0, 1.25);
  float across = length(p - (lamp + axis * t));
  float width = mix(0.025, radius * 0.95, min(t, 1.0));
  float haze = 0.85 + 0.15 * sin(p.x * 23.0 + u_time * 0.7) *
                          sin(p.y * 17.0 - u_time * 0.5);
  col += light * exp(-across * across / (width * width)) *
         (1.0 - smoothstep(0.92, 1.12, t)) * 0.22 * haze;

  // Lamp: hot core and bloom.
  float ld = dot(p - lamp, p - lamp);
  col += light * (exp(-ld * 1400.0) * 1.3 + exp(-ld * 70.0) * 0.18);

  // Slow rays fanning out from the ball through the haze.
  vec2 from_ball = p - ball;
  float dist = length(from_ball);
  float ang = atan(from_ball.y, from_ball.x);
  float rays = pow(max(0.0, sin(ang * 11.0 + spin * 2.0)) *
                       max(0.0, sin(ang * 7.0 - spin * 1.3 + 1.7)), 5.0);
  col += light * rays * 0.07 * smoothstep(radius, radius * 1.3, dist) *
         exp(-(dist - radius) * 2.4);

  // Hanging wire.
  float wire = (1.0 - smoothstep(0.6 * px, 1.6 * px, abs(p.x - ball.x))) *
               step(ball.y + radius * 0.96, p.y);
  col = mix(col, vec3(0.32, 0.32, 0.36), wire * 0.8);

  // The mirror ball.
  vec2 d = (p - ball) / radius;
  float r2 = dot(d, d);
  if (r2 < 1.0) {
    vec3 n = vec3(d, sqrt(1.0 - r2));          // view space, z to viewer
    vec3 b = rot_y(rot_x(n, -TILT), -spin);    // ball space
    float lat = asin(clamp(b.y, -1.0, 1.0));
    float lon = atan(b.z, b.x);
    float row_f = (lat + PI * 0.5) / PI * ROWS;
    float row = min(floor(row_f), ROWS - 1.0);
    float lat_c = (row + 0.5) / ROWS * PI - PI * 0.5;
    float cols = max(4.0, floor(ROWS * 2.0 * cos(lat_c) + 0.5));
    float col_f = (lon + PI) / TAU * cols;
    float col_i = mod(floor(col_f), cols);
    float lon_c = (col_i + 0.5) / cols * TAU - PI;

    // Dark grout between tiles.
    vec2 tile = vec2(fract(col_f), fract(row_f));
    float edge = min(min(tile.x, 1.0 - tile.x), min(tile.y, 1.0 - tile.y));
    float grout = smoothstep(0.03, 0.13, edge);

    // Each flat tile reflects along its own (slightly misaligned) normal.
    float h = hash12(vec2(row, col_i));
    float h2 = hash12(vec2(col_i, row) + 7.3);
    vec3 facet = vec3(cos(lat_c) * cos(lon_c), sin(lat_c), cos(lat_c) * sin(lon_c));
    vec3 fn = normalize(rot_x(rot_y(facet, spin), TILT) +
                        (vec3(h, h2, 0.5) - 0.5) * 0.07);
    vec3 refl = reflect(vec3(0.0, 0.0, -1.0), fn);
    float align = max(dot(refl, to_lamp), 0.0);

    // Mirrors show the dim room, lit by the lamp where they line up.
    vec3 room = mix(vec3(0.06, 0.055, 0.09), vec3(0.40, 0.38, 0.48),
                    0.5 + 0.5 * refl.y);
    vec3 ball_col = room * (0.45 + 1.0 * h * h);
    ball_col += light * (pow(align, 5.0) * 0.40 + pow(align, 40.0) * 1.3 +
                         pow(align, 700.0) * 5.0);
    ball_col += light * 0.10 * max(dot(n, to_lamp), 0.0);
    ball_col += rainbow(h * 5.0 + u_time * 0.05) * 0.07 * step(0.86, h2);
    ball_col *= mix(0.2, 1.0, grout);
    ball_col *= 0.55 + 0.45 * n.z;  // darker toward the silhouette

    float rim = 1.0 - smoothstep(1.0 - 2.0 * px / radius, 1.0, sqrt(r2));
    col = mix(col, ball_col, rim);
  }

  // Star glints popping on the lit side of the ball.
  vec3 half_vec = normalize(to_lamp + vec3(0.0, 0.0, 1.0));
  vec2 hot = ball + half_vec.xy * radius;
  for (int i = 0; i < 6; ++i) {
    float fi = float(i);
    float phase = u_time * 0.8 + fi * 0.618;
    float cycle = floor(phase);
    float life = fract(phase);
    float g1 = hash12(vec2(cycle, fi));
    float g2 = hash12(vec2(fi, cycle) + 3.7);
    vec2 pos = hot + (vec2(g1, g2) - 0.5) * radius * 1.1;
    vec2 to_center = pos - ball;
    float len = length(to_center);
    if (len > radius * 0.95) {
      pos = ball + to_center / len * radius * 0.95;
    }
    float env = sin(PI * life);
    env *= env;
    vec2 q = p - pos;
    float size = 0.6 + 0.8 * hash12(vec2(cycle, fi) + 11.0);
    float arms = exp(-abs(q.x) * 140.0) * exp(-abs(q.y) * 13.0 / size) +
                 exp(-abs(q.y) * 140.0) * exp(-abs(q.x) * 13.0 / size);
    vec2 qd = vec2(q.x + q.y, q.x - q.y) * 0.7071;
    arms += 0.4 * (exp(-abs(qd.x) * 160.0) * exp(-abs(qd.y) * 30.0 / size) +
                   exp(-abs(qd.y) * 160.0) * exp(-abs(qd.x) * 30.0 / size));
    float core = exp(-dot(q, q) * 5000.0);
    col += light * (arms * 0.9 + core * 1.6) * env;
  }

  // Soft shoulder instead of a hard clip on the brightest glints.
  col = col / (1.0 + max(col - 1.0, 0.0));
  frag = vec4(clamp(col, 0.0, 1.0), clamp(u_alpha, 0.0, 1.0));
}
)glsl";

// Textured quads for song title / artist (Cairo-rasterized atlas).
constexpr const char* kGlTextVs = R"glsl(
layout(location = 0) in vec2 a_pos;
layout(location = 1) in vec2 a_uv;
layout(location = 2) in vec4 a_color;
uniform vec2 u_resolution;
out vec2 v_uv;
out vec4 v_color;
void main() {
  v_uv = a_uv;
  v_color = a_color;
  vec2 ndc = vec2(a_pos.x / u_resolution.x * 2.0 - 1.0,
                  1.0 - a_pos.y / u_resolution.y * 2.0);
  gl_Position = vec4(ndc, 0.0, 1.0);
}
)glsl";

constexpr const char* kGlTextFs = R"glsl(
in vec2 v_uv;
in vec4 v_color;
uniform sampler2D u_tex;
uniform float u_pulse;
uniform float u_effect_alpha;
out vec4 frag;
void main() {
  vec4 t = texture(u_tex, v_uv);
  float a = t.a * v_color.a * clamp(u_effect_alpha, 0.0, 1.0);
  float heat = 1.0 + u_pulse * 0.55;
  vec3 rgb = t.rgb * v_color.rgb * heat * a;
  frag = vec4(rgb, a);
}
)glsl";

// GTK prefers GLES when an area allows both APIs. Desktop GL 3.3 is the
// path this renderer was built and tested on, so use it whenever the display
// can make such a context, and fall back to GLES 3.0 only when it cannot.
GdkGLAPI pick_gl_api(GtkWidget* widget) {
  GdkDisplay* display = widget ? gtk_widget_get_display(widget) : nullptr;
  if (display == nullptr) {
    return static_cast<GdkGLAPI>(GDK_GL_API_GL | GDK_GL_API_GLES);
  }
  GError* err = nullptr;
  GdkGLContext* probe = gdk_display_create_gl_context(display, &err);
  if (probe == nullptr) {
    util::log_warn("beat", std::string{"GL probe: no GL support on display: "} +
                               (err && err->message ? err->message : "?"));
    g_clear_error(&err);
    // Let the area try anyway; a failure there falls back to Cairo.
    return static_cast<GdkGLAPI>(GDK_GL_API_GL | GDK_GL_API_GLES);
  }
  gdk_gl_context_set_allowed_apis(probe, GDK_GL_API_GL);
  gdk_gl_context_set_required_version(probe, 3, 3);
  const bool desktop_ok = gdk_gl_context_realize(probe, &err) != FALSE;
  if (!desktop_ok) {
    util::log_info("beat",
                   std::string{"GL probe: desktop GL 3.3 unavailable ("} +
                       (err && err->message ? err->message : "?") +
                       "); using GLES 3.0");
    g_clear_error(&err);
  }
  gdk_gl_context_clear_current();
  g_object_unref(probe);
  return desktop_ok ? GDK_GL_API_GL : GDK_GL_API_GLES;
}

}  // namespace

bool BeatStage::gl_log_errors(const char* where) {
  bool any = false;
  for (;;) {
    const GLenum err = glGetError();
    if (err == GL_NO_ERROR) {
      break;
    }
    any = true;
    ++gl_error_lines_;
    if (gl_error_lines_ > kMaxGlErrorLines) {
      continue;  // already said enough this session; keep draining
    }
    const char* name = "UNKNOWN";
    switch (err) {
      case GL_INVALID_ENUM:
        name = "INVALID_ENUM";
        break;
      case GL_INVALID_VALUE:
        name = "INVALID_VALUE";
        break;
      case GL_INVALID_OPERATION:
        name = "INVALID_OPERATION";
        break;
      case GL_INVALID_FRAMEBUFFER_OPERATION:
        name = "INVALID_FRAMEBUFFER_OPERATION";
        break;
      case GL_OUT_OF_MEMORY:
        name = "OUT_OF_MEMORY";
        break;
      default:
        break;
    }
    char code_buf[16];
    std::snprintf(code_buf, sizeof(code_buf), "%x",
                  static_cast<unsigned>(err));
    util::log_warn("beat", std::string{"gl_error where="} + where +
                               " code=0x" + code_buf + " name=" + name);
    if (gl_error_lines_ == kMaxGlErrorLines) {
      util::log_warn("beat", "further GL errors this session are not logged");
    }
  }
  return any;
}

void BeatStage::fail_gl(const char* reason) {
  util::log_error("beat", std::string{"OpenGL home fx failed; falling back to "
                                      "Cairo. reason="} +
                              reason + " log_path=" + util::log_path());
  const bool was_opengl = use_opengl_;
  gl_failed_ = true;
  idle_alpha_ = 0.0f;  // the idle scene is OpenGL only
  // Callers are on the realize/render path with the context current (or the
  // area reported an error, which destroy_gl_resources checks for).
  destroy_gl_resources();
  use_opengl_ = false;
  if (stage_stack_) {
    gtk_stack_set_visible_child_name(GTK_STACK(stage_stack_), "cairo");
  }
  if (was_opengl && renderer_changed_) {
    renderer_changed_(false);
  }
  queue_redraw();
}

void BeatStage::set_renderer_changed_callback(
    std::function<void(bool)> callback) {
  renderer_changed_ = std::move(callback);
}

unsigned BeatStage::compile_shader(unsigned type, const char* header,
                                   const char* src, const char* label) {
  const unsigned shader = glCreateShader(type);
  const char* parts[] = {header, src};
  glShaderSource(shader, 2, parts, nullptr);
  glCompileShader(shader);
  int ok = 0;
  glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    char log[1024];
    glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
    util::log_error(
        "beat",
        std::string{"shader compile failed label="} + label +
            " type=" +
            (type == GL_VERTEX_SHADER
                 ? "vertex"
                 : (type == GL_FRAGMENT_SHADER ? "fragment" : "other")) +
            " info=" + log);
    glDeleteShader(shader);
    return 0;
  }
  util::log_debug("beat", std::string{"shader compile ok label="} + label);
  return shader;
}

unsigned BeatStage::link_program(unsigned vs, unsigned fs, const char* label) {
  if (!vs || !fs) {
    return 0;
  }
  const unsigned prog = glCreateProgram();
  glAttachShader(prog, vs);
  glAttachShader(prog, fs);
  glLinkProgram(prog);
  int ok = 0;
  glGetProgramiv(prog, GL_LINK_STATUS, &ok);
  if (!ok) {
    char log[1024];
    glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
    util::log_error("beat", std::string{"shader link failed label="} + label +
                                " info=" + log);
    glDeleteProgram(prog);
    return 0;
  }
  util::log_debug("beat", std::string{"shader link ok label="} + label +
                              " program=" + std::to_string(prog));
  return prog;
}

void BeatStage::destroy_gl_resources() {
  GlObject* const objects[] = {&gl_vbo_,     &gl_vao_,        &gl_empty_vao_,
                               &gl_text_tex_, &gl_program_,   &gl_bg_program_,
                               &gl_text_program_, &gl_disco_program_};
  bool any = gl_ready_;
  for (const GlObject* object : objects) {
    any = any || object->get() != 0;
  }
  if (any) {
    util::log_info("beat", "destroying OpenGL beat resources");
  }
  bool deleted = false;
  if (any && GTK_IS_GL_AREA(gl_area_)) {
    gtk_gl_area_make_current(gl_area_);
    if (!gtk_gl_area_get_error(gl_area_)) {
      for (GlObject* object : objects) {
        object->reset();
      }
      gl_log_errors("destroy_gl_resources");
      deleted = true;
    }
  }
  if (!deleted) {
    // No usable context: the names went with it.
    for (GlObject* object : objects) {
      object->forget();
    }
  }
  gl_vbo_capacity_ = 0;
  gl_text_tex_w_ = 0;
  gl_text_tex_h_ = 0;
  text_texture_dirty_ = true;
  gl_ready_ = false;
  gl_logged_first_frame_ = false;
  gl_logged_active_geometry_ = false;
  gl_logged_zero_size_ = false;
  gl_frames_ = 0;
  gl_error_frames_ = 0;
  gl_error_lines_ = 0;
}

void BeatStage::on_gl_realize() {
  if (!GTK_IS_GL_AREA(gl_area_)) {
    util::log_error("beat", "on_gl_realize: gl_area_ missing");
    return;
  }
  if (gl_failed_) {
    // The area stays in the stack after a failure and can be realized again
    // when the window is; do not build a pipeline nobody will show.
    util::log_info("beat", "GL realize skipped after prior failure");
    return;
  }
  util::log_info("beat", "GL realize begin (need GL 3.3 core or GLES 3.0)");
  gtk_gl_area_make_current(gl_area_);
  if (GError* err = gtk_gl_area_get_error(gl_area_)) {
    fail_gl(err->message ? err->message : "gtk_gl_area_get_error");
    return;
  }

  GdkGLContext* context = gtk_gl_area_get_context(gl_area_);
  int major = 0;
  int minor = 0;
  if (context) {
    gdk_gl_context_get_version(context, &major, &minor);
  }
  gl_is_gles_ = gtk_gl_area_get_api(gl_area_) == GDK_GL_API_GLES;

  const char* vendor =
      reinterpret_cast<const char*>(glGetString(GL_VENDOR));
  const char* renderer =
      reinterpret_cast<const char*>(glGetString(GL_RENDERER));
  const char* version =
      reinterpret_cast<const char*>(glGetString(GL_VERSION));
  const char* glsl =
      reinterpret_cast<const char*>(glGetString(GL_SHADING_LANGUAGE_VERSION));
  util::log_info("beat",
                 std::string{"GL context api="} +
                     (gl_is_gles_ ? "gles" : "gl") + " version=" +
                     std::to_string(major) + "." + std::to_string(minor) +
                     " vendor=" + (vendor ? vendor : "?") +
                     " renderer=" + (renderer ? renderer : "?") +
                     " gl_version=" + (version ? version : "?") +
                     " glsl=" + (glsl ? glsl : "?"));

  // GTK asks for its own minimum; the shaders need GL 3.3 or GLES 3.0.
  const int need_major = 3;
  const int need_minor = gl_is_gles_ ? 0 : 3;
  if (major < need_major || (major == need_major && minor < need_minor)) {
    fail_gl(gl_is_gles_ ? "GLES context older than 3.0"
                        : "GL context older than 3.3");
    return;
  }

  const char* header = gl_is_gles_ ? kGlesHeader : kGlHeader;
  // Shaders are deleted when these go out of scope; linked programs keep
  // what they need.
  const ScopedGlShader vs{compile_shader(GL_VERTEX_SHADER, header, kGlVs,
                                         "mesh_vs")};
  const ScopedGlShader fs{compile_shader(GL_FRAGMENT_SHADER, header, kGlFs,
                                         "mesh_fs")};
  const ScopedGlShader bg_vs{
      compile_shader(GL_VERTEX_SHADER, header, kGlBgVs, "bg_vs")};
  const ScopedGlShader bg_fs{
      compile_shader(GL_FRAGMENT_SHADER, header, kGlBgFs, "bg_fs")};
  const ScopedGlShader text_vs{
      compile_shader(GL_VERTEX_SHADER, header, kGlTextVs, "text_vs")};
  const ScopedGlShader text_fs{
      compile_shader(GL_FRAGMENT_SHADER, header, kGlTextFs, "text_fs")};
  if (!vs || !fs || !bg_vs || !bg_fs || !text_vs || !text_fs) {
    fail_gl(!vs || !fs ? "mesh shader compile"
                       : (!bg_vs || !bg_fs ? "backdrop shader compile"
                                           : "text shader compile"));
    return;
  }
  gl_program_.adopt(link_program(vs, fs, "mesh"));
  gl_bg_program_.adopt(link_program(bg_vs, bg_fs, "backdrop"));
  gl_text_program_.adopt(link_program(text_vs, text_fs, "text"));
  if (!gl_program_ || !gl_bg_program_ || !gl_text_program_) {
    // fail_gl frees whichever programs did link.
    fail_gl(!gl_program_ ? "mesh program link"
                         : (!gl_bg_program_ ? "backdrop program link"
                                            : "text program link"));
    return;
  }

  gl_u_resolution_ = glGetUniformLocation(gl_program_, "u_resolution");
  gl_u_mode_ = glGetUniformLocation(gl_program_, "u_mode");
  gl_u_pulse_ = glGetUniformLocation(gl_program_, "u_pulse");
  gl_u_effect_alpha_ = glGetUniformLocation(gl_program_, "u_effect_alpha");
  gl_bg_u_resolution_ = glGetUniformLocation(gl_bg_program_, "u_resolution");
  gl_bg_u_time_ = glGetUniformLocation(gl_bg_program_, "u_time");
  gl_bg_u_pulse_ = glGetUniformLocation(gl_bg_program_, "u_pulse");
  gl_bg_u_hue_ = glGetUniformLocation(gl_bg_program_, "u_hue");
  gl_bg_u_spin_ = glGetUniformLocation(gl_bg_program_, "u_spin");
  gl_text_u_resolution_ =
      glGetUniformLocation(gl_text_program_, "u_resolution");
  gl_text_u_tex_ = glGetUniformLocation(gl_text_program_, "u_tex");
  gl_text_u_pulse_ = glGetUniformLocation(gl_text_program_, "u_pulse");
  gl_text_u_effect_alpha_ =
      glGetUniformLocation(gl_text_program_, "u_effect_alpha");

  util::log_info(
      "beat",
      std::string{"uniforms mesh(res="} + std::to_string(gl_u_resolution_) +
          " mode=" + std::to_string(gl_u_mode_) +
          " pulse=" + std::to_string(gl_u_pulse_) +
          " effect_alpha=" + std::to_string(gl_u_effect_alpha_) +
          ") bg(res=" + std::to_string(gl_bg_u_resolution_) +
          " time=" + std::to_string(gl_bg_u_time_) +
          " pulse=" + std::to_string(gl_bg_u_pulse_) +
          " hue=" + std::to_string(gl_bg_u_hue_) +
          " spin=" + std::to_string(gl_bg_u_spin_) + ")");

  if (gl_u_resolution_ < 0 || gl_u_mode_ < 0 || gl_bg_u_resolution_ < 0) {
    fail_gl("required shader uniforms missing");
    return;
  }

  gl_empty_vao_.generate();
  gl_vao_.generate();
  gl_vbo_.generate();
  gl_vbo_capacity_ = 0;
  glBindVertexArray(gl_vao_);
  glBindBuffer(GL_ARRAY_BUFFER, gl_vbo_);
  glEnableVertexAttribArray(0);
  glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(GlVertex),
                        reinterpret_cast<void*>(offsetof(GlVertex, x)));
  glEnableVertexAttribArray(1);
  glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(GlVertex),
                        reinterpret_cast<void*>(offsetof(GlVertex, u)));
  glEnableVertexAttribArray(2);
  glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(GlVertex),
                        reinterpret_cast<void*>(offsetof(GlVertex, r)));
  glBindVertexArray(0);

  glDisable(GL_CULL_FACE);
  glDisable(GL_DEPTH_TEST);
  glEnable(GL_BLEND);
  glBlendFunc(GL_SRC_ALPHA, GL_ONE);

  if (gl_log_errors("on_gl_realize")) {
    fail_gl("GL errors during realize setup");
    return;
  }

  gl_ready_ = true;
  gl_failed_ = false;
  gl_logged_first_frame_ = false;
  gl_frames_ = 0;
  util::log_info(
      "beat",
      std::string{"OpenGL beat stage ready pipeline=shaded_glow api="} +
          (gl_is_gles_ ? "gles" : "gl") +
          " programs(mesh=" + std::to_string(gl_program_.get()) +
          " bg=" + std::to_string(gl_bg_program_.get()) +
          ") vao=" + std::to_string(gl_vao_.get()) +
          " empty_vao=" + std::to_string(gl_empty_vao_.get()) +
          " vbo=" + std::to_string(gl_vbo_.get()) +
          " log_path=" + util::log_path());
}

void BeatStage::gl_upload_vertices(const std::vector<GlVertex>& verts) {
  const std::size_t bytes = verts.size() * sizeof(GlVertex);
  if (bytes > gl_vbo_capacity_) {
    // Grow with headroom so steady-state frames never reallocate.
    gl_vbo_capacity_ = std::max(bytes + bytes / 2, sizeof(GlVertex) * 4096);
    glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(gl_vbo_capacity_),
                 nullptr, GL_STREAM_DRAW);
  } else {
    // Orphan: the driver hands back fresh storage instead of stalling on
    // the previous draw that still reads the old contents.
    glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(gl_vbo_capacity_),
                 nullptr, GL_STREAM_DRAW);
  }
  glBufferSubData(GL_ARRAY_BUFFER, 0, static_cast<GLsizeiptr>(bytes),
                  verts.data());
}


void BeatStage::on_gl_unrealize() {
  util::log_info("beat", "GL unrealize");
  destroy_gl_resources();
}

bool BeatStage::on_gl_render() {
  if (!gl_ready_ || !GTK_IS_GL_AREA(gl_area_)) {
    if (use_opengl_ && !gl_logged_zero_size_) {
      util::log_warn("beat",
                     std::string{"GL render skipped ready="} +
                         (gl_ready_ ? "true" : "false") +
                         " gl_area=" + (gl_area_ ? "yes" : "no"));
      gl_logged_zero_size_ = true;
    }
    return TRUE;
  }
  const int width = gtk_widget_get_width(GTK_WIDGET(gl_area_));
  const int height = gtk_widget_get_height(GTK_WIDGET(gl_area_));
  if (width <= 0 || height <= 0) {
    if (!gl_logged_zero_size_) {
      util::log_warn("beat",
                     "GL render skipped zero-size widget width=" +
                         std::to_string(width) +
                         " height=" + std::to_string(height));
      gl_logged_zero_size_ = true;
    }
    return TRUE;
  }
  gl_logged_zero_size_ = false;
  gtk_gl_area_make_current(gl_area_);
  if (GError* err = gtk_gl_area_get_error(gl_area_)) {
    fail_gl(err->message ? err->message : "render-time gtk_gl_area error");
    return TRUE;
  }
  // Bind the area's FBO explicitly (required on some GTK/Mesa paths).
  gtk_gl_area_attach_buffers(gl_area_);
  const unsigned errors_before = gl_error_lines_;
  gl_draw_frame(width, height);
  glFlush();
  gl_log_errors("on_gl_render");
  if (gl_error_lines_ != errors_before) {
    if (++gl_error_frames_ >= kMaxGlErrorFrames) {
      fail_gl("GL errors on every frame");
    }
  } else {
    gl_error_frames_ = 0;
  }
  return TRUE;
}

void BeatStage::ensure_gl_area() {
  if (gl_area_) {
    return;
  }
  if (!stage_stack_) {
    util::log_error("beat", "ensure_gl_area: stage_stack_ missing");
    return;
  }
  if (gl_failed_) {
    util::log_warn("beat", "ensure_gl_area: skipped gl_failed=true");
    return;
  }
  gl_area_ = GTK_GL_AREA(gtk_gl_area_new());
  // Desktop GL 3.3 core, or GLES 3.0 where that is all the driver offers
  // (ARM boards, some VMs). on_gl_realize checks the version it got.
  const GdkGLAPI api = pick_gl_api(stage_stack_);
  gtk_gl_area_set_allowed_apis(gl_area_, api);
  if (api == GDK_GL_API_GL) {
    gtk_gl_area_set_required_version(gl_area_, 3, 3);
  } else if (api == GDK_GL_API_GLES) {
    gtk_gl_area_set_required_version(gl_area_, 3, 0);
  }
  // No depth buffer — screen-space additive FX only; an uncleared depth
  // buffer + accidental depth-test enable was a black-geometry footgun.
  gtk_gl_area_set_has_depth_buffer(gl_area_, FALSE);
  gtk_gl_area_set_has_stencil_buffer(gl_area_, FALSE);
  gtk_gl_area_set_auto_render(gl_area_, FALSE);
  gtk_widget_set_hexpand(GTK_WIDGET(gl_area_), TRUE);
  gtk_widget_set_vexpand(GTK_WIDGET(gl_area_), TRUE);
  if (!presentation_) {
    gtk_widget_set_cursor_from_name(GTK_WIDGET(gl_area_), "pointer");
  }
  g_signal_connect_swapped(gl_area_, "realize",
                           G_CALLBACK(+[](gpointer self) {
                             static_cast<BeatStage*>(self)->on_gl_realize();
                           }),
                           this);
  g_signal_connect_swapped(gl_area_, "unrealize",
                           G_CALLBACK(+[](gpointer self) {
                             static_cast<BeatStage*>(self)->on_gl_unrealize();
                           }),
                           this);
  g_signal_connect(
      gl_area_, "render",
      G_CALLBACK(+[](GtkGLArea*, GdkGLContext*, gpointer self) -> gboolean {
        return static_cast<BeatStage*>(self)->on_gl_render() ? TRUE : FALSE;
      }),
      this);
  gtk_stack_add_named(GTK_STACK(stage_stack_), GTK_WIDGET(gl_area_), "gl");
  bind_click_toggle(GTK_WIDGET(gl_area_));
  util::log_info("beat",
                 std::string{"GtkGLArea created api="} +
                     (api == GDK_GL_API_GL
                          ? "gl"
                          : (api == GDK_GL_API_GLES ? "gles" : "gl|gles")) +
                     " auto_render=false depth=false");
}

void BeatStage::ensure_gl_text_resources() {
  if (!gl_ready_ || !gl_text_program_) {
    return;
  }
  if (!gl_text_tex_) {
    gl_text_tex_.generate();
    gl_text_tex_w_ = 0;
    gl_text_tex_h_ = 0;
    text_texture_dirty_ = true;
  }
  if (text_texture_dirty_) {
    rebuild_gl_text_texture();
  }
}

void BeatStage::rebuild_gl_text_texture() {
  if (!gl_text_tex_) {
    return;
  }
  constexpr int tw = 512;
  constexpr int th = 256;
  cairo_surface_t* surf =
      cairo_image_surface_create(CAIRO_FORMAT_ARGB32, tw, th);
  if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
    util::log_warn("beat", "text texture surface allocation failed");
    cairo_surface_destroy(surf);
    return;  // stays dirty; retried next frame
  }
  cairo_t* cr = cairo_create(surf);
  cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
  cairo_paint(cr);
  cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

  float r = 1;
  float g = 1;
  float b = 1;
  float r2 = 1;
  float g2 = 1;
  float b2 = 1;
  current_palette(r, g, b, r2, g2, b2);

  const std::string title =
      track_title_.empty() ? (track_artist_.empty() ? "Radio" : track_artist_)
                           : track_title_;
  cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL,
                         CAIRO_FONT_WEIGHT_BOLD);
  cairo_set_font_size(cr, 42.0);
  cairo_text_extents_t ext{};
  cairo_text_extents(cr, title.c_str(), &ext);
  float scale = 1.0f;
  if (ext.width > tw - 24.0) {
    scale = static_cast<float>((tw - 24.0) / ext.width);
    cairo_set_font_size(cr, 42.0 * scale);
    cairo_text_extents(cr, title.c_str(), &ext);
  }
  const float title_x = (tw - ext.width) * 0.5f - ext.x_bearing;
  const float title_y = th * 0.42f;
  for (int i = 3; i >= 1; --i) {
    cairo_set_source_rgba(cr, r, g, b, 0.12 * i);
    cairo_move_to(cr, title_x, title_y);
    cairo_text_path(cr, title.c_str());
    cairo_set_line_width(cr, 2.0 + i * 2.5);
    cairo_stroke(cr);
  }
  cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.95);
  cairo_move_to(cr, title_x, title_y);
  cairo_show_text(cr, title.c_str());

  float y = title_y + 42.0 * scale * 0.85f;
  if (!track_artist_.empty() && track_artist_ != title) {
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL,
                           CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, 26.0);
    cairo_text_extents(cr, track_artist_.c_str(), &ext);
    float as = 1.0f;
    if (ext.width > tw - 24.0) {
      as = static_cast<float>((tw - 24.0) / ext.width);
      cairo_set_font_size(cr, 26.0 * as);
      cairo_text_extents(cr, track_artist_.c_str(), &ext);
    }
    cairo_set_source_rgba(cr, r2, g2, b2, 0.9);
    cairo_move_to(cr, (tw - ext.width) * 0.5f - ext.x_bearing, y);
    cairo_show_text(cr, track_artist_.c_str());
    y += 26.0 * as * 1.05f;
  }
  if (!track_album_.empty()) {
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_ITALIC,
                           CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, 18.0);
    cairo_text_extents(cr, track_album_.c_str(), &ext);
    if (ext.width > tw - 24.0) {
      cairo_set_font_size(cr, 18.0 * ((tw - 24.0) / ext.width));
      cairo_text_extents(cr, track_album_.c_str(), &ext);
    }
    cairo_set_source_rgba(cr, r2, g2, b2, 0.65);
    cairo_move_to(cr, (tw - ext.width) * 0.5f - ext.x_bearing, y);
    cairo_show_text(cr, track_album_.c_str());
  }

  cairo_surface_flush(surf);
  const unsigned char* data = cairo_image_surface_get_data(surf);
  const int stride = cairo_image_surface_get_stride(surf);
  if (data == nullptr || stride != tw * 4) {
    util::log_warn("beat", "text texture surface unusable stride=" +
                               std::to_string(stride));
    cairo_destroy(cr);
    cairo_surface_destroy(surf);
    return;
  }
  // Cairo ARGB32 is a native-endian uint32 with A in the high byte. Repack
  // into RGBA bytes: endian-independent, and valid on GLES (no GL_BGRA).
  std::vector<unsigned char> rgba(static_cast<std::size_t>(tw) * th * 4);
  for (std::size_t i = 0; i < static_cast<std::size_t>(tw) * th; ++i) {
    std::uint32_t px = 0;
    std::memcpy(&px, data + i * 4, sizeof(px));
    rgba[i * 4 + 0] = static_cast<unsigned char>((px >> 16) & 0xff);
    rgba[i * 4 + 1] = static_cast<unsigned char>((px >> 8) & 0xff);
    rgba[i * 4 + 2] = static_cast<unsigned char>(px & 0xff);
    rgba[i * 4 + 3] = static_cast<unsigned char>((px >> 24) & 0xff);
  }
  glBindTexture(GL_TEXTURE_2D, gl_text_tex_);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
  glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
  if (gl_text_tex_w_ == tw && gl_text_tex_h_ == th) {
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, tw, th, GL_RGBA, GL_UNSIGNED_BYTE,
                    rgba.data());
  } else {
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, tw, th, 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, rgba.data());
  }
  glBindTexture(GL_TEXTURE_2D, 0);
  cairo_destroy(cr);
  cairo_surface_destroy(surf);
  gl_text_tex_w_ = tw;
  gl_text_tex_h_ = th;
  text_texture_dirty_ = false;
  gl_log_errors("rebuild_gl_text_texture");
  util::log_debug("beat", "text texture rebuilt " + std::to_string(tw) + "x" +
                              std::to_string(th));
}

void BeatStage::gl_emit_textured_quad(float x0, float y0, float x1, float y1,
                                      float u0, float v0, float u1, float v1,
                                      float r, float g, float b, float a) {
  if (gl_text_tris_.size() + 6 > kMaxBatchVerts || !std::isfinite(x0) ||
      !std::isfinite(y0) || !std::isfinite(x1) || !std::isfinite(y1)) {
    return;
  }
  auto vert = [&](float x, float y, float u, float v) {
    GlVertex out;
    out.x = x;
    out.y = y;
    out.u = u;
    out.v = v;
    out.r = r;
    out.g = g;
    out.b = b;
    out.a = a;
    return out;
  };
  gl_text_tris_.push_back(vert(x0, y0, u0, v0));
  gl_text_tris_.push_back(vert(x1, y0, u1, v0));
  gl_text_tris_.push_back(vert(x1, y1, u1, v1));
  gl_text_tris_.push_back(vert(x0, y0, u0, v0));
  gl_text_tris_.push_back(vert(x1, y1, u1, v1));
  gl_text_tris_.push_back(vert(x0, y1, u0, v1));
}

void BeatStage::gl_flush_text(int width, int height) {
  if (!gl_text_program_ || gl_text_tris_.empty() || !gl_text_tex_) {
    gl_text_tris_.clear();
    return;
  }
  glDisable(GL_CULL_FACE);
  glDisable(GL_DEPTH_TEST);
  glEnable(GL_BLEND);
  glBlendFunc(GL_ONE, GL_ONE);
  glUseProgram(gl_text_program_);
  glUniform2f(gl_text_u_resolution_, static_cast<float>(width),
              static_cast<float>(height));
  if (gl_text_u_pulse_ >= 0) {
    glUniform1f(gl_text_u_pulse_, std::clamp(pulse_, 0.0f, 1.0f));
  }
  if (gl_text_u_effect_alpha_ >= 0) {
    glUniform1f(gl_text_u_effect_alpha_, std::clamp(effect_alpha_, 0.0f, 1.0f));
  }
  if (gl_text_u_tex_ >= 0) {
    glUniform1i(gl_text_u_tex_, 0);
  }
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, gl_text_tex_);
  glBindVertexArray(gl_vao_);
  glBindBuffer(GL_ARRAY_BUFFER, gl_vbo_);
  gl_upload_vertices(gl_text_tris_);
  glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(gl_text_tris_.size()));
  glBindTexture(GL_TEXTURE_2D, 0);
  glBindVertexArray(0);
  gl_text_tris_.clear();
  gl_log_errors("gl_flush_text");
}

void BeatStage::gl_draw_track_text_fx(int width, int height) {
  if (presentation_ || !has_track_text()) {
    return;
  }
  ensure_gl_text_resources();
  if (!gl_text_tex_ || gl_text_tex_w_ <= 0) {
    return;
  }

  float r = 1;
  float g = 1;
  float b = 1;
  float r2 = 1;
  float g2 = 1;
  float b2 = 1;
  current_palette(r, g, b, r2, g2, b2);
  const float aspect =
      static_cast<float>(gl_text_tex_w_) /
      std::max(1.0f, static_cast<float>(gl_text_tex_h_));

  auto emit_card = [&](float cx, float cy, float card_w, float alpha,
                       float tint_r, float tint_g, float tint_b,
                       float ang = 0.0f) {
    const float card_h = card_w / aspect;
    const float hw = card_w * 0.5f;
    const float hh = card_h * 0.5f;
    float corners[4][2] = {{-hw, -hh}, {hw, -hh}, {hw, hh}, {-hw, hh}};
    const float uvs[4][2] = {{0.0f, 0.0f}, {1.0f, 0.0f}, {1.0f, 1.0f}, {0.0f, 1.0f}};
    for (auto& c : corners) {
      rotate2(c[0], c[1], ang);
      c[0] += cx;
      c[1] += cy;
    }
    auto vert = [&](int i) {
      GlVertex out;
      out.x = corners[i][0];
      out.y = corners[i][1];
      out.u = uvs[i][0];
      out.v = uvs[i][1];
      out.r = tint_r;
      out.g = tint_g;
      out.b = tint_b;
      out.a = alpha;
      return out;
    };
    gl_text_tris_.push_back(vert(0));
    gl_text_tris_.push_back(vert(1));
    gl_text_tris_.push_back(vert(2));
    gl_text_tris_.push_back(vert(0));
    gl_text_tris_.push_back(vert(2));
    gl_text_tris_.push_back(vert(3));
  };

  switch (effect_) {
    case Effect::TitleWave: {
      // Soft rings behind title.
      const float cx = width * 0.5f;
      const float cy = height * 0.5f;
      for (int i = 0; i < 6; ++i) {
        const float t = i / 6.0f;
        const float rad =
            (20.0f + t * std::min(width, height) * 0.38f + pulse_ * 28.0f) *
            cam_zoom_;
        const float a = (1.0f - t) * (0.2f + pulse_ * 0.5f);
        constexpr int segs = 40;
        for (int s = 0; s < segs; ++s) {
          const float a0 = s * (kTau / segs) + cam_spin_ * 0.3f;
          const float a1 = (s + 1) * (kTau / segs) + cam_spin_ * 0.3f;
          gl_emit_line(cx + std::cos(a0) * rad, cy + std::sin(a0) * rad, 0,
                       cx + std::cos(a1) * rad, cy + std::sin(a1) * rad, 0,
                       (i & 1) ? r2 : r, (i & 1) ? g2 : g, (i & 1) ? b2 : b, a,
                       3.0f);
        }
      }
      const float wave = std::sin(time_ * 1.4f) * (10.0f + pulse_ * 18.0f);
      const float card_w =
          std::min(width * 0.92f, 280.0f * cam_zoom_ * (1.0f + pulse_ * 0.25f));
      emit_card(cx + std::sin(time_ * 0.7f) * 8.0f, cy + wave, card_w,
                0.95f, r, g, b);
      break;
    }
    case Effect::NameHalo: {
      const float cx = width * 0.5f;
      const float cy = height * 0.5f;
      const int rays = 20;
      for (int i = 0; i < rays; ++i) {
        const float a = time_ * (0.4f + pulse_) + i * (kTau / rays);
        const float len =
            std::min(width, height) * cam_zoom_ * (0.18f + pulse_ * 0.35f);
        gl_emit_line(cx, cy, 0, cx + std::cos(a) * len, cy + std::sin(a) * len,
                     0, (i & 1) ? r2 : r, (i & 1) ? g2 : g, (i & 1) ? b2 : b,
                     0.25f + pulse_ * 0.5f, 3.5f);
      }
      for (int i = 0; i < 5; ++i) {
        const float t = i / 5.0f;
        const float rad =
            (16.0f + t * std::min(width, height) * 0.36f + pulse_ * 24.0f) *
            cam_zoom_;
        constexpr int segs = 36;
        for (int s = 0; s < segs; ++s) {
          const float a0 = s * (kTau / segs);
          const float a1 = (s + 1) * (kTau / segs);
          gl_emit_line(cx + std::cos(a0) * rad, cy + std::sin(a0) * rad, 0,
                       cx + std::cos(a1) * rad, cy + std::sin(a1) * rad, 0, r, g,
                       b, (1.0f - t) * (0.2f + pulse_ * 0.45f), 2.5f);
        }
      }
      emit_card(cx, cy,
                std::min(width * 0.9f, 300.0f * cam_zoom_ * (1.0f + pulse_ * 0.3f)),
                0.98f, r, g, b);
      break;
    }
    case Effect::CreditFly: {
      for (const auto& star : stars_) {
        float sx0 = star.x;
        float sy0 = star.y;
        rotate2(sx0, sy0, cam_spin_ * 0.4f);
        const float z = std::max(0.05f, star.z);
        const float scale = 0.55f * std::min(width, height) * cam_zoom_;
        const float sx = width * 0.5f + (sx0 / z) * scale;
        const float sy = height * 0.5f + (sy0 / z) * scale;
        const float bright = std::clamp(1.15f - z, 0.15f, 1.0f);
        gl_emit_point(sx, sy, 0, star.r, star.g, star.b, 0.4f + bright * 0.5f,
                      star.size * (4.0f + bright * 6.0f));
      }
      for (int i = 0; i < 5; ++i) {
        const float t = std::fmod(time_ * 0.22f + i * 0.2f, 1.0f);
        const float z = 0.15f + t * 1.8f;
        float sx = 0;
        float sy = 0;
        project3(0.0f, (t - 0.5f) * 0.9f, z * 0.4f, sx, sy, width, height);
        const float card_w =
            std::min(width * 0.85f, (120.0f + (1.0f - t) * 200.0f) * cam_zoom_);
        const float alpha = (1.0f - t) * (0.4f + pulse_ * 0.5f);
        emit_card(sx, sy, card_w, alpha, (i & 1) ? r2 : r, (i & 1) ? g2 : g,
                  (i & 1) ? b2 : b);
      }
      break;
    }
    case Effect::EchoStack: {
      const float cx = width * 0.5f;
      const float cy = height * 0.5f;
      constexpr int copies = 5;
      const float spin = time_ * 0.32f;
      const float orbit_x = std::min(width, height) * 0.14f;
      const float orbit_y = std::min(width, height) * 0.055f;
      const float beat = 1.0f + pulse_ * 0.1f;

      struct Layer {
        int index = 0;
        float depth = 0;
        float ang = 0;
      };
      std::array<Layer, copies> layers{};
      for (int i = 0; i < copies; ++i) {
        layers[static_cast<std::size_t>(i)].index = i;
        layers[static_cast<std::size_t>(i)].ang = spin + i * (kTau / copies);
        layers[static_cast<std::size_t>(i)].depth =
            0.5f + 0.5f * std::cos(layers[static_cast<std::size_t>(i)].ang);
      }
      std::sort(layers.begin(), layers.end(),
                [](const Layer& a, const Layer& b) { return a.depth < b.depth; });

      gl_emit_point(cx, cy, 0, r, g, b, 0.12f + pulse_ * 0.1f,
                    std::min(width, height) * 0.55f);

      for (const auto& layer : layers) {
        const float x = cx + std::cos(layer.ang) * orbit_x * beat;
        const float y = cy + std::sin(layer.ang) * orbit_y * beat;
        const float card_w =
            std::min(width * 0.82f,
                     (150.0f + layer.depth * 140.0f) * cam_zoom_ * beat);
        const float alpha = 0.2f + layer.depth * 0.8f;
        const float rot = layer.ang * 0.35f + time_ * 0.12f;
        const bool front = layer.depth > 0.82f;
        emit_card(x, y, card_w, alpha, front ? r : r2, front ? g : g2,
                  front ? b : b2, rot);
      }
      break;
    }
    default:
      break;
  }
}

void BeatStage::gl_emit_sprite_quad(float x, float y, float r, float g, float b,
                                    float a, float size, int mode) {
  if (!(a > 0.001f) || !(size >= 0.5f) || !std::isfinite(x) ||
      !std::isfinite(y) || !std::isfinite(size)) {
    return;
  }
  if ((mode == 0 ? gl_sprites_ : gl_ribbons_).size() + 6 > kMaxBatchVerts) {
    return;
  }
  const float h = size * 0.5f;
  auto vert = [&](float px, float py, float u, float v) {
    GlVertex out;
    out.x = px;
    out.y = py;
    out.u = u;
    out.v = v;
    out.r = r;
    out.g = g;
    out.b = b;
    out.a = a;
    return out;
  };
  auto& dst = (mode == 0) ? gl_sprites_ : gl_ribbons_;
  // Two triangles covering the quad; uv in [-1,1] for disc/ribbon shading.
  dst.push_back(vert(x - h, y - h, -1.0f, -1.0f));
  dst.push_back(vert(x + h, y - h, 1.0f, -1.0f));
  dst.push_back(vert(x + h, y + h, 1.0f, 1.0f));
  dst.push_back(vert(x - h, y - h, -1.0f, -1.0f));
  dst.push_back(vert(x + h, y + h, 1.0f, 1.0f));
  dst.push_back(vert(x - h, y + h, -1.0f, 1.0f));
}

void BeatStage::gl_emit_point(float x, float y, float z, float r, float g,
                              float b, float a, float size) {
  (void)z;
  // Soft halo + hot core as UV quads (not GL_POINTS).
  gl_emit_sprite_quad(x, y, r, g, b, a * 0.34f,
                      std::min(160.0f, size * 2.5f), 0);
  gl_emit_sprite_quad(x, y, std::min(1.0f, r * 1.2f), std::min(1.0f, g * 1.15f),
                      std::min(1.0f, b * 1.1f), std::min(1.0f, a * 1.05f),
                      std::max(2.5f, size), 0);
}

void BeatStage::gl_emit_ribbon(float x0, float y0, float x1, float y1, float r,
                              float g, float b, float a, float half_width) {
  float dx = x1 - x0;
  float dy = y1 - y0;
  const float len = std::sqrt(dx * dx + dy * dy);
  // Negated compares also reject NaN coordinates.
  if (!(len >= 0.5f) || !std::isfinite(len) || !(half_width >= 0.25f) ||
      !(a > 0.001f) || gl_ribbons_.size() + 6 > kMaxBatchVerts) {
    return;
  }
  dx /= len;
  dy /= len;
  const float nx = -dy * half_width;
  const float ny = dx * half_width;
  auto vert = [&](float x, float y, float across, float along) {
    GlVertex v;
    v.x = x;
    v.y = y;
    v.u = across;
    v.v = along;
    v.r = r;
    v.g = g;
    v.b = b;
    v.a = a;
    return v;
  };
  gl_ribbons_.push_back(vert(x0 + nx, y0 + ny, 1.0f, 0.0f));
  gl_ribbons_.push_back(vert(x0 - nx, y0 - ny, -1.0f, 0.0f));
  gl_ribbons_.push_back(vert(x1 + nx, y1 + ny, 1.0f, 1.0f));
  gl_ribbons_.push_back(vert(x0 - nx, y0 - ny, -1.0f, 0.0f));
  gl_ribbons_.push_back(vert(x1 - nx, y1 - ny, -1.0f, 1.0f));
  gl_ribbons_.push_back(vert(x1 + nx, y1 + ny, 1.0f, 1.0f));
}

void BeatStage::gl_emit_line(float x0, float y0, float z0, float x1, float y1,
                             float z1, float r, float g, float b, float a,
                             float width) {
  (void)z0;
  (void)z1;
  const float w = std::max(1.2f, width);
  gl_emit_ribbon(x0, y0, x1, y1, r, g, b, a * 0.3f, w * 1.85f);
  gl_emit_ribbon(x0, y0, x1, y1, std::min(1.0f, r * 1.15f),
                 std::min(1.0f, g * 1.1f), std::min(1.0f, b * 1.05f), a,
                 w * 0.55f);
}

void BeatStage::gl_draw_shaded_backdrop(int width, int height) {
  if (!gl_bg_program_ || !gl_empty_vao_) {
    return;
  }
  glUseProgram(gl_bg_program_);
  glUniform2f(gl_bg_u_resolution_, static_cast<float>(width),
              static_cast<float>(height));
  glUniform1f(gl_bg_u_time_, time_);
  glUniform1f(gl_bg_u_pulse_, std::clamp(pulse_, 0.0f, 1.0f));
  glUniform1f(gl_bg_u_hue_, hue_);
  glUniform1f(gl_bg_u_spin_, cam_spin_);
  glDisable(GL_CULL_FACE);
  glDisable(GL_DEPTH_TEST);
  glDisable(GL_BLEND);
  glBindVertexArray(gl_empty_vao_);
  glDrawArrays(GL_TRIANGLES, 0, 3);
  glBindVertexArray(0);
  glEnable(GL_BLEND);
  glBlendFunc(GL_ONE, GL_ONE);
}

bool BeatStage::ensure_disco_program() {
  if (gl_disco_program_) {
    return true;
  }
  if (disco_failed_) {
    return false;
  }
  const char* header = gl_is_gles_ ? kGlesHeader : kGlHeader;
  const ScopedGlShader vs{
      compile_shader(GL_VERTEX_SHADER, header, kGlBgVs, "disco_vs")};
  const ScopedGlShader fs{
      compile_shader(GL_FRAGMENT_SHADER, header, kGlDiscoFs, "disco_fs")};
  if (vs && fs) {
    gl_disco_program_.adopt(link_program(vs, fs, "disco"));
  }
  if (gl_disco_program_) {
    gl_disco_u_resolution_ =
        glGetUniformLocation(gl_disco_program_, "u_resolution");
    gl_disco_u_time_ = glGetUniformLocation(gl_disco_program_, "u_time");
    gl_disco_u_alpha_ = glGetUniformLocation(gl_disco_program_, "u_alpha");
  }
  if (!gl_disco_program_ || gl_disco_u_resolution_ < 0 ||
      gl_disco_u_alpha_ < 0 || gl_log_errors("ensure_disco_program")) {
    // The beat effects keep their own programs; only the idle scene is lost.
    gl_disco_program_.reset();
    disco_failed_ = true;
    idle_alpha_ = 0.0f;
    util::log_warn("beat", "idle disco scene disabled: shader build failed");
    return false;
  }
  util::log_info("beat", "idle disco scene ready program=" +
                             std::to_string(gl_disco_program_.get()));
  return true;
}

void BeatStage::gl_draw_disco(int width, int height) {
  if (!gl_empty_vao_ || !ensure_disco_program()) {
    return;
  }
  glUseProgram(gl_disco_program_);
  glUniform2f(gl_disco_u_resolution_, static_cast<float>(width),
              static_cast<float>(height));
  if (gl_disco_u_time_ >= 0) {
    glUniform1f(gl_disco_u_time_, idle_time_);
  }
  glUniform1f(gl_disco_u_alpha_, std::clamp(idle_alpha_, 0.0f, 1.0f));
  glEnable(GL_BLEND);
  glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
  glBindVertexArray(gl_empty_vao_);
  glDrawArrays(GL_TRIANGLES, 0, 3);
  glBindVertexArray(0);
  // Effects drawn after this expect premultiplied additive blending.
  glBlendFunc(GL_ONE, GL_ONE);
}

void BeatStage::gl_flush_batches(int width, int height) {
  if (!gl_program_) {
    util::log_warn("beat", "gl_flush_batches skipped: mesh program missing");
    gl_sprites_.clear();
    gl_ribbons_.clear();
    return;
  }
  const std::size_t sprite_verts = gl_sprites_.size();
  const std::size_t ribbon_verts = gl_ribbons_.size();

  glDisable(GL_CULL_FACE);
  glDisable(GL_DEPTH_TEST);
  glEnable(GL_BLEND);
  // Premultiplied additive: frag RGB already includes alpha.
  glBlendFunc(GL_ONE, GL_ONE);

  glUseProgram(gl_program_);
  glUniform2f(gl_u_resolution_, static_cast<float>(width),
              static_cast<float>(height));
  if (gl_u_pulse_ >= 0) {
    glUniform1f(gl_u_pulse_, std::clamp(pulse_, 0.0f, 1.0f));
  }
  if (gl_u_effect_alpha_ >= 0) {
    glUniform1f(gl_u_effect_alpha_, std::clamp(effect_alpha_, 0.0f, 1.0f));
  }

  glBindVertexArray(gl_vao_);
  glBindBuffer(GL_ARRAY_BUFFER, gl_vbo_);

  if (effect_alpha_ <= 0.001f) {
    gl_sprites_.clear();
    gl_ribbons_.clear();
    glBindVertexArray(0);
    return;
  }

  if (!gl_ribbons_.empty()) {
    glUniform1i(gl_u_mode_, 1);
    gl_upload_vertices(gl_ribbons_);
    glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(gl_ribbons_.size()));
  }
  if (!gl_sprites_.empty()) {
    glUniform1i(gl_u_mode_, 0);
    gl_upload_vertices(gl_sprites_);
    glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(gl_sprites_.size()));
  }

  glBindVertexArray(0);
  gl_sprites_.clear();
  gl_ribbons_.clear();

  if (!gl_logged_first_frame_) {
    gl_logged_first_frame_ = true;
    util::log_info(
        "beat",
        std::string{"GL first frame size="} + std::to_string(width) + "x" +
            std::to_string(height) + " active=" + (active_ ? "true" : "false") +
            " sprite_verts=" + std::to_string(sprite_verts) +
            " ribbon_verts=" + std::to_string(ribbon_verts));
  }
  if (active_ && !gl_logged_active_geometry_ &&
      sprite_verts + ribbon_verts > 0) {
    gl_logged_active_geometry_ = true;
    util::log_info(
        "beat",
        std::string{"GL active geometry ok effect="} + effect_name(effect_) +
            " sprite_verts=" + std::to_string(sprite_verts) +
            " ribbon_verts=" + std::to_string(ribbon_verts) +
            " particles=" + std::to_string(particles_.size()) +
            " stars=" + std::to_string(stars_.size()) +
            " pulse=" + std::to_string(pulse_) +
            " frames=" + std::to_string(gl_frames_));
  }
  gl_log_errors("gl_flush_batches");
}

void BeatStage::gl_draw_frame(int width, int height) {
  // HiDPI: framebuffer is scale times the CSS size; NDC still uses CSS
  // width/height so widget-space particle coords map across the full area.
  const int scale =
      GTK_IS_WIDGET(gl_area_) ? gtk_widget_get_scale_factor(GTK_WIDGET(gl_area_))
                              : 1;
  glViewport(0, 0, std::max(1, width * scale), std::max(1, height * scale));
  ++gl_frames_;

  // Force known state every frame — GtkGLArea/Mesa may leave cull/depth on.
  glDisable(GL_CULL_FACE);
  glDisable(GL_DEPTH_TEST);
  glDisable(GL_SCISSOR_TEST);

  // Opaque clear so a failed backdrop never leaves an undefined/black buffer.
  float br = 0.04f;
  float bg = 0.05f;
  float bb = 0.09f;
  color_from_hue(std::fmod(hue_ + 0.55f, 1.0f), 0.45f, 0.12f + pulse_ * 0.06f,
                 br, bg, bb);
  glDisable(GL_BLEND);
  glClearColor(br, bg, bb, 1.0f);
  glClear(GL_COLOR_BUFFER_BIT);
  gl_sprites_.clear();
  gl_ribbons_.clear();
  // A fully faded-in idle scene covers the backdrop; skip drawing it.
  if (idle_alpha_ < 1.0f) {
    gl_draw_shaded_backdrop(width, height);
  }
  if (idle_alpha_ > 0.0f) {
    gl_draw_disco(width, height);
  }
  if (gl_frames_ == 1) {
    util::log_info("beat",
                   std::string{"GL frame 1 cleared scale="} +
                       std::to_string(scale) + " css=" + std::to_string(width) +
                       "x" + std::to_string(height) + " fb=" +
                       std::to_string(width * scale) + "x" +
                       std::to_string(height * scale));
  }

  if (!active_ && rockets_.empty() && particles_.empty() && stars_.empty() &&
      pulse_ <= 0.02f) {
    gl_flush_batches(width, height);
    return;
  }

  float r = 1;
  float g = 1;
  float b = 1;
  float r2 = 1;
  float g2 = 1;
  float b2 = 1;
  current_palette(r, g, b, r2, g2, b2);

  auto cam_xy = [&](float x, float y, float& ox, float& oy) {
    float dx = x - width * 0.5f;
    float dy = y - height * 0.5f;
    rotate2(dx, dy, cam_spin_ * 0.25f);
    ox = width * 0.5f + dx * cam_zoom_;
    oy = height * 0.5f + dy * cam_zoom_;
  };

  auto emit_particle = [&](const Particle& p, float size_mul) {
    const float a = std::clamp(p.life / p.max_life, 0.0f, 1.0f);
    float sx = p.x;
    float sy = p.y;
    cam_xy(p.x, p.y, sx, sy);
    gl_emit_point(sx, sy, 0, p.r, p.g, p.b, a,
                  p.size * size_mul * (1.1f + a) * cam_zoom_);
  };

  switch (effect_) {
    case Effect::Fireworks:
      for (const auto& rocket : rockets_) {
        float sx = 0;
        float sy = 0;
        cam_xy(rocket.x, rocket.y, sx, sy);
        gl_emit_point(sx, sy, 0, rocket.r, rocket.g, rocket.b, 1.0f, 10.0f);
      }
      for (const auto& p : particles_) {
        emit_particle(p, 3.4f);
      }
      break;
    case Effect::PulseRings: {
      const float cx = width * 0.5f;
      const float cy = height * 0.52f;
      for (int i = 0; i < 8; ++i) {
        const float t = i / 8.0f;
        const float rad =
            (18.0f + t * std::min(width, height) * 0.42f + pulse_ * 34.0f) *
            cam_zoom_;
        const float a = (1.0f - t) * (0.28f + pulse_ * 0.7f);
        constexpr int segs = 48;
        for (int s = 0; s < segs; ++s) {
          const float a0 = s * (kTau / segs) + cam_spin_ * 0.4f;
          const float a1 = (s + 1) * (kTau / segs) + cam_spin_ * 0.4f;
          gl_emit_line(cx + std::cos(a0) * rad, cy + std::sin(a0) * rad, 0,
                       cx + std::cos(a1) * rad, cy + std::sin(a1) * rad, 0,
                       (i & 1) ? r2 : r, (i & 1) ? g2 : g, (i & 1) ? b2 : b, a,
                       4.5f + pulse_ * 3.0f);
        }
      }
      gl_emit_point(cx, cy, 0, r, g, b, 0.65f + pulse_ * 0.35f,
                    22.0f + pulse_ * 36.0f);
      break;
    }
    case Effect::NeonBars: {
      const int n = static_cast<int>(bar_levels_.size());
      const float gap = 3.0f;
      const float bar_w =
          std::max(3.0f, (width - 16.0f - gap * (n - 1)) / n);
      for (int i = 0; i < n; ++i) {
        const float level =
            std::clamp(bar_levels_[static_cast<std::size_t>(i)] + pulse_ * 0.15f,
                       0.0f, 1.0f);
        const float h = std::max(4.0f, level * (height - 24.0f));
        const float x = 8.0f + i * (bar_w + gap) + bar_w * 0.5f;
        const float y0 = static_cast<float>(height - 10);
        const float y1 = y0 - h;
        float sx0 = 0;
        float sy0 = 0;
        float sx1 = 0;
        float sy1 = 0;
        cam_xy(x, y0, sx0, sy0);
        cam_xy(x, y1, sx1, sy1);
        const bool alt = (i & 1) == 0;
        gl_emit_line(sx0, sy0, 0, sx1, sy1, 0, alt ? r : r2, alt ? g : g2,
                     alt ? b : b2, 0.55f + level * 0.45f, bar_w * 1.35f);
        gl_emit_point(sx1, sy1, 0, alt ? r : r2, alt ? g : g2, alt ? b : b2,
                      0.7f + level * 0.3f, bar_w * 2.2f);
      }
      break;
    }
    case Effect::Starburst: {
      const float cx = width * 0.5f;
      const float cy = height * 0.5f;
      const int rays = 28;
      for (int i = 0; i < rays; ++i) {
        const float a =
            time_ * (0.45f + pulse_) + i * (kTau / rays) + cam_spin_;
        const float len = std::min(width, height) * cam_zoom_ *
                          (0.22f + pulse_ * 0.45f + overall_ * 0.14f);
        gl_emit_line(cx, cy, 0, cx + std::cos(a) * len, cy + std::sin(a) * len,
                     0, (i & 1) ? r2 : r, (i & 1) ? g2 : g, (i & 1) ? b2 : b,
                     0.35f + pulse_ * 0.6f, 5.0f + pulse_ * 4.0f);
      }
      gl_emit_point(cx, cy, 0, r, g, b, 0.85f, 28.0f + pulse_ * 40.0f);
      break;
    }
    case Effect::Fountain:
    case Effect::ColorSnow:
      for (const auto& p : particles_) {
        emit_particle(p, effect_ == Effect::ColorSnow ? 4.0f : 3.2f);
      }
      break;
    case Effect::Vortex: {
      const float cx = width * 0.5f;
      const float cy = height * 0.5f;
      const float min_dim =
          static_cast<float>(std::min(width, height)) * cam_zoom_;
      const float spin = time_ * 0.85f;
      for (int i = 0; i < 8; ++i) {
        const float t = i / 8.0f;
        const float rad =
            (16.0f + t * min_dim * 0.72f) * (1.0f + pulse_ * 0.05f);
        const float a = (1.0f - t) * (0.15f + pulse_ * 0.3f);
        constexpr int segs = 48;
        const float start = spin + t * 0.4f;
        for (int s = 0; s < segs; ++s) {
          const float a0 = start + s * (4.2f / segs);
          const float a1 = start + (s + 1) * (4.2f / segs);
          gl_emit_line(cx + std::cos(a0) * rad, cy + std::sin(a0) * rad, 0,
                       cx + std::cos(a1) * rad, cy + std::sin(a1) * rad, 0,
                       (i & 1) ? r2 : r, (i & 1) ? g2 : g, (i & 1) ? b2 : b, a,
                       2.2f);
        }
      }
      for (const auto& p : particles_) {
        const float a = std::clamp(p.life / p.max_life, 0.0f, 1.0f);
        gl_emit_point(p.x, p.y, 0, p.r, p.g, p.b, 0.18f + a * 0.28f,
                      p.size * (3.6f + a * 1.2f));
        gl_emit_point(p.x, p.y, 0, p.r, p.g, p.b, 0.55f + a * 0.45f,
                      p.size * (2.4f + a * 0.9f));
      }
      break;
    }
    case Effect::Rain:
      for (const auto& p : particles_) {
        const float a = std::clamp(p.life / p.max_life, 0.0f, 1.0f);
        float sx0 = 0;
        float sy0 = 0;
        float sx1 = 0;
        float sy1 = 0;
        cam_xy(p.x, p.y, sx0, sy0);
        cam_xy(p.x + p.vx * 0.03f, p.y + 14.0f + pulse_ * 10.0f, sx1, sy1);
        gl_emit_line(sx0, sy0, 0, sx1, sy1, 0, p.r, p.g, p.b, a,
                     p.size * 2.2f + 2.0f);
      }
      break;
    case Effect::StarField:
    case Effect::Lattice: {
      if (effect_ == Effect::Lattice) {
        constexpr int grid = 7;
        float pts[7][7][2];
        for (int j = 0; j < grid; ++j) {
          for (int i = 0; i < grid; ++i) {
            const float u = (i / static_cast<float>(grid - 1) - 0.5f) * 2.0f;
            const float v = (j / static_cast<float>(grid - 1) - 0.5f) * 2.0f;
            const float wave =
                std::sin(time_ * 2.0f + u * 3.0f + v * 2.0f) *
                (0.15f + pulse_ * 0.25f);
            project3(u + wave, v + wave * 0.6f,
                     0.35f + std::sin(time_ + i + j) * 0.2f, pts[j][i][0],
                     pts[j][i][1], width, height);
          }
        }
        for (int j = 0; j < grid; ++j) {
          for (int i = 0; i < grid; ++i) {
            const bool alt = ((i + j) & 1) == 0;
            gl_emit_point(pts[j][i][0], pts[j][i][1], 0, alt ? r : r2,
                          alt ? g : g2, alt ? b : b2, 0.55f + pulse_ * 0.4f,
                          7.0f + pulse_ * 7.0f);
            if (i + 1 < grid) {
              gl_emit_line(pts[j][i][0], pts[j][i][1], 0, pts[j][i + 1][0],
                           pts[j][i + 1][1], 0, alt ? r : r2, alt ? g : g2,
                           alt ? b : b2, 0.3f + pulse_ * 0.35f, 3.0f);
            }
            if (j + 1 < grid) {
              gl_emit_line(pts[j][i][0], pts[j][i][1], 0, pts[j + 1][i][0],
                           pts[j + 1][i][1], 0, alt ? r : r2, alt ? g : g2,
                           alt ? b : b2, 0.3f + pulse_ * 0.35f, 3.0f);
            }
          }
        }
      }
      for (const auto& star : stars_) {
        float sx0 = star.x;
        float sy0 = star.y;
        rotate2(sx0, sy0, cam_spin_ * 0.4f);
        const float z = std::max(0.05f, star.z);
        const float scale = 0.55f * std::min(width, height) * cam_zoom_;
        const float sx = width * 0.5f + (sx0 / z) * scale;
        const float sy = height * 0.5f + (sy0 / z) * scale;
        const float pz = z + 0.05f + pulse_ * 0.05f;
        const float px = width * 0.5f + (sx0 / pz) * scale;
        const float py = height * 0.5f + (sy0 / pz) * scale;
        const float bright = std::clamp(1.15f - z, 0.15f, 1.0f);
        gl_emit_line(px, py, 0, sx, sy, 0, star.r, star.g, star.b,
                     0.4f + bright * 0.55f, 3.5f + bright * 3.0f);
        gl_emit_point(sx, sy, 0, star.r, star.g, star.b, 0.55f + bright * 0.45f,
                      star.size * (5.5f + bright * 10.0f));
      }
      break;
    }
    case Effect::Tunnel: {
      const float cx = width * 0.5f;
      const float cy = height * 0.5f;
      for (int i = 0; i < 16; ++i) {
        const float t =
            (i + std::fmod(time_ * (1.4f + pulse_ * 2.4f), 1.0f)) / 16.0f;
        const float rad =
            std::min(width, height) * 0.48f * t * cam_zoom_;
        const float a = (1.0f - t) * (0.3f + pulse_ * 0.7f);
        const float rot = cam_spin_ * 0.6f + t * 0.4f;
        const bool alt = (i & 1) == 0;
        constexpr int segs = 4;
        for (int s = 0; s < segs; ++s) {
          const float a0 = rot + s * (kTau / segs);
          const float a1 = rot + (s + 1) * (kTau / segs);
          const float rx = rad;
          const float ry = rad * (static_cast<float>(height) /
                                  std::max(1.0f, static_cast<float>(width)));
          gl_emit_line(cx + std::cos(a0) * rx, cy + std::sin(a0) * ry, 0,
                       cx + std::cos(a1) * rx, cy + std::sin(a1) * ry, 0,
                       alt ? r : r2, alt ? g : g2, alt ? b : b2, a,
                       4.5f + pulse_ * 3.0f);
        }
      }
      gl_emit_point(cx, cy, 0, r, g, b, 0.35f + pulse_ * 0.4f,
                    30.0f + pulse_ * 50.0f);
      break;
    }
    case Effect::Orbits: {
      float cx = 0;
      float cy = 0;
      project3(0, 0, 0, cx, cy, width, height);
      gl_emit_point(cx, cy, 0, r, g, b, 0.7f + pulse_ * 0.3f,
                    24.0f + pulse_ * 32.0f);
      for (std::size_t i = 0; i < orbiters_.size(); ++i) {
        const auto& o = orbiters_[i];
        const float x = std::cos(o.angle) * (o.radius * 0.012f);
        const float y = std::sin(o.angle) * (o.radius * 0.009f);
        const float z = std::sin(o.angle * 0.5f + time_) * 0.35f;
        float sx = 0;
        float sy = 0;
        project3(x, y, z, sx, sy, width, height);
        const bool alt = (i & 1) == 0;
        gl_emit_point(sx, sy, 0, alt ? r : r2, alt ? g : g2, alt ? b : b2,
                      0.7f + pulse_ * 0.3f, o.size * (3.4f + pulse_ * 3.0f));
        gl_emit_line(cx, cy, 0, sx, sy, 0, alt ? r : r2, alt ? g : g2,
                     alt ? b : b2, 0.3f + pulse_ * 0.3f, 3.5f);
      }
      break;
    }
    case Effect::Helix: {
      constexpr int turns = 64;
      const float spin = time_ * 0.55f;
      const float rad_scale =
          1.0f + std::sin(time_ * 0.7f) * 0.035f + pulse_ * 0.035f;
      const float min_dim = static_cast<float>(std::min(width, height));
      float prev_x[2] = {0, 0};
      float prev_y[2] = {0, 0};
      bool have_prev = false;
      for (int i = 0; i < turns; ++i) {
        const float t = i / static_cast<float>(turns - 1);
        const float ang = t * kTau * 3.0f + spin;
        const float rad = (18.0f + t * min_dim * 0.28f) * rad_scale;
        for (int strand = 0; strand < 2; ++strand) {
          const float a = ang + strand * (kTau * 0.5f);
          float wx = std::cos(a) * rad * 0.018f;
          float wy = (t - 0.5f) * 1.6f;
          float wz = std::sin(a) * rad * 0.018f + (t - 0.5f) * 0.25f;
          float sx = 0;
          float sy = 0;
          project3(wx, wy, wz, sx, sy, width, height);
          const bool alt = strand == 0;
          const float depth_a =
              0.35f + (1.0f - std::fabs(t - 0.5f) * 1.35f) * 0.4f;
          gl_emit_point(sx, sy, 0, alt ? r : r2, alt ? g : g2, alt ? b : b2,
                        depth_a, 5.5f + pulse_ * 1.5f);
          if (have_prev) {
            gl_emit_line(prev_x[strand], prev_y[strand], 0, sx, sy, 0,
                         alt ? r : r2, alt ? g : g2, alt ? b : b2,
                         depth_a * 0.9f, 3.2f + pulse_ * 0.8f);
          }

          if ((i % 2) == 0) {
            const float tw =
                0.5f +
                0.5f * std::sin(time_ * 4.8f + i * 1.9f + strand * 2.1f);
            const float spark =
                tw * tw * (0.3f + pulse_ * 0.7f + overall_ * 0.15f);
            if (spark > 0.16f) {
              gl_emit_point(sx, sy, 0, 1.0f, 1.0f, 1.0f, spark,
                            3.5f + spark * 8.0f);
              gl_emit_point(sx, sy, 0, alt ? r2 : r, alt ? g2 : g,
                            alt ? b2 : b, spark * 0.55f, 8.0f + spark * 10.0f);
            }
          }
          prev_x[strand] = sx;
          prev_y[strand] = sy;
        }
        have_prev = true;
      }
      for (const auto& p : particles_) {
        const float a = std::clamp(p.life / p.max_life, 0.0f, 1.0f);
        const float tw =
            0.55f + 0.45f * std::sin(time_ * 9.0f + p.x * 0.07f + p.y * 0.05f);
        gl_emit_point(p.x, p.y, 0, p.r, p.g, p.b, a * (0.4f + tw * 0.6f),
                      p.size * (2.2f + tw * 2.0f));
        gl_emit_point(p.x, p.y, 0, 1.0f, 1.0f, 1.0f, a * tw * 0.75f,
                      p.size * 1.2f);
      }
      break;
    }
    case Effect::Kaleido: {
      const float cx = width * 0.5f;
      const float cy = height * 0.5f;
      const float min_dim =
          static_cast<float>(std::min(width, height)) * cam_zoom_;
      constexpr int folds = 8;
      constexpr int rings = 4;
      const float spin = time_ * 0.28f + cam_spin_ * 0.35f;
      const float bloom = 1.0f + pulse_ * 0.2f + overall_ * 0.06f;

      gl_emit_point(cx, cy, 0, r, g, b, 0.35f + pulse_ * 0.35f,
                    28.0f + pulse_ * 36.0f);

      for (int ring = rings - 1; ring >= 0; --ring) {
        const float t = (ring + 1) / static_cast<float>(rings);
        const float rad = min_dim * (0.07f + t * 0.34f) * bloom;
        const float petal = min_dim * (0.035f + (1.0f - t) * 0.045f) * bloom;
        const float alpha = 0.2f + (1.0f - t) * 0.45f + pulse_ * 0.25f;
        const float ring_spin = spin * ((ring & 1) ? -0.75f : 1.0f);
        const float half = (kTau / folds) * 0.38f;

        for (int f = 0; f < folds; ++f) {
          const float a = f * (kTau / folds) + ring_spin;
          const bool alt = ((f + ring) & 1) == 0;
          const float tip_x = cx + std::cos(a) * (rad + petal);
          const float tip_y = cy + std::sin(a) * (rad + petal);
          const float base_x = cx + std::cos(a) * (rad - petal * 0.85f);
          const float base_y = cy + std::sin(a) * (rad - petal * 0.85f);
          const float s0x = cx + std::cos(a - half) * rad;
          const float s0y = cy + std::sin(a - half) * rad;
          const float s1x = cx + std::cos(a + half) * rad;
          const float s1y = cy + std::sin(a + half) * rad;
          const float cr_ = alt ? r : r2;
          const float cg_ = alt ? g : g2;
          const float cb_ = alt ? b : b2;
          const float lw = 3.2f + pulse_ * 2.4f;

          gl_emit_line(tip_x, tip_y, 0, s0x, s0y, 0, cr_, cg_, cb_, alpha, lw);
          gl_emit_line(s0x, s0y, 0, base_x, base_y, 0, cr_, cg_, cb_, alpha, lw);
          gl_emit_line(base_x, base_y, 0, s1x, s1y, 0, cr_, cg_, cb_, alpha, lw);
          gl_emit_line(s1x, s1y, 0, tip_x, tip_y, 0, cr_, cg_, cb_, alpha, lw);
          gl_emit_point((tip_x + base_x) * 0.5f, (tip_y + base_y) * 0.5f, 0,
                        cr_, cg_, cb_, alpha * 0.45f, petal * 1.1f);
          gl_emit_point(tip_x, tip_y, 0, alt ? r2 : r, alt ? g2 : g,
                        alt ? b2 : b, 0.35f + pulse_ * 0.45f,
                        5.0f + pulse_ * 6.0f);
        }

        // Soft connecting ring.
        constexpr int segs = 48;
        for (int s = 0; s < segs; ++s) {
          const float a0 = s * (kTau / segs) + ring_spin;
          const float a1 = (s + 1) * (kTau / segs) + ring_spin;
          const float rr = rad + petal * 0.15f;
          gl_emit_line(cx + std::cos(a0) * rr, cy + std::sin(a0) * rr, 0,
                       cx + std::cos(a1) * rr, cy + std::sin(a1) * rr, 0,
                       (ring & 1) ? r2 : r, (ring & 1) ? g2 : g,
                       (ring & 1) ? b2 : b, 0.15f + pulse_ * 0.2f, 2.8f);
        }
      }
      break;
    }
    case Effect::TitleWave:
    case Effect::NameHalo:
    case Effect::CreditFly:
    case Effect::EchoStack:
      gl_draw_track_text_fx(width, height);
      break;
    default:
      for (const auto& p : particles_) {
        emit_particle(p, 3.0f);
      }
      break;
  }

  gl_flush_batches(width, height);
  gl_flush_text(width, height);
}

}  // namespace radio::ui
