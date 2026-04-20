// Signo: FFmpeg + Raylib Video Player (C++)
// Multi-layer alpha compositing, YUV→GPU pipeline, lock-free ring buffer
// Usage: signo <video_file> [layer2] [layer3] [layer4]
//   Keys: SPACE=pause, L=loop toggle, H=HUD toggle, Q/ESC=quit
#include "raylib.h"
#include "rlgl.h"
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include "icon_data.h"
#include "decoder.h"

// ── Embedded shaders (avoids file-path issues on Windows) ────────────
static const char* YUV_VS = R"GLSL(
#version 330
in vec3 vertexPosition;
in vec2 vertexTexCoord;
out vec2 fragTexCoord;
uniform mat4 mvp;
void main() {
    fragTexCoord = vertexTexCoord;
    gl_Position = mvp * vec4(vertexPosition, 1.0);
}
)GLSL";

static const char* YUV_FS = R"GLSL(
#version 330
in vec2 fragTexCoord;
out vec4 finalColor;
uniform sampler2D texture_y;
uniform sampler2D texture_u;
uniform sampler2D texture_v;
uniform sampler2D texture_a;
uniform int       has_alpha;
void main() {
    float y = texture(texture_y, fragTexCoord).r;
    float u = texture(texture_u, fragTexCoord).r - 0.5;
    float v = texture(texture_v, fragTexCoord).r - 0.5;
    float r = y + 1.5748 * v;
    float g = y - 0.1873 * u - 0.4681 * v;
    float b = y + 1.8556 * u;
    float a = 1.0;
    if (has_alpha != 0) a = texture(texture_a, fragTexCoord).r;
    finalColor = vec4(clamp(r, 0.0, 1.0), clamp(g, 0.0, 1.0), clamp(b, 0.0, 1.0), a);
}
)GLSL";

#ifdef _WIN32
extern "C" {
    typedef unsigned int UINT;
    __declspec(dllimport) UINT __stdcall timeBeginPeriod(UINT uPeriod);
    __declspec(dllimport) UINT __stdcall timeEndPeriod(UINT uPeriod);
}
#endif

// ── Constants ────────────────────────────────────────────────────────
static constexpr int    WIN_W       = 1280;
static constexpr int    WIN_H       = 720;
static constexpr int    MAX_LAYERS  = 4;
static constexpr int    HIST_N      = 120;
static constexpr int    CSV_N       = 10000;

// ── Colors ───────────────────────────────────────────────────────────
static const Color COL_BG         = {26, 26, 46, 255};
static const Color COL_TEXT       = {200, 200, 200, 255};
static const Color COL_SPARK      = {0, 255, 128, 255};
static const Color COL_SPARK_BG   = {40, 40, 60, 200};
static const Color COL_SPARK_MID  = {100, 100, 120, 100};
static const Color COL_WARN       = {220, 20, 60, 255};

// ── CSV Record ───────────────────────────────────────────────────────
struct FrameRecord {
    unsigned long long frame_number;
    unsigned long long delta_us;
    double             smoothness;
    int                decode_ring_depth;
    int                layers_active;
};

// ── Per-layer GPU state ──────────────────────────────────────────────
struct LayerGPU {
    unsigned int tex_y;    // GL texture IDs
    unsigned int tex_u;
    unsigned int tex_v;
    unsigned int tex_a;
    int          width;
    int          height;
    bool         allocated;
    bool         has_alpha;
};

// ── Global State ─────────────────────────────────────────────────────
static unsigned long long frame_count = 0;
static double hist[HIST_N];
static int    hist_idx   = 0;
static int    hist_count = 0;

static FrameRecord csv_buf[CSV_N];
static int csv_idx   = 0;
static int csv_count = 0;

static bool paused   = false;
static bool show_hud = true;

using SteadyClock = std::chrono::steady_clock;
static SteadyClock::time_point prev_time;

// Per-layer playback sync: relative PTS timing immune to seek-latency drift
struct LayerSync {
    int64_t                 base_pts_us;     // PTS of last displayed frame
    SteadyClock::time_point base_wall;       // wall time when that frame was shown
    bool                    established;     // have we shown at least one frame?
};
static LayerSync layer_sync[MAX_LAYERS] = {};

// ── Telemetry helpers ────────────────────────────────────────────────
static double hist_mean() {
    if (hist_count == 0) return 0.0;
    double s = 0.0;
    for (int i = 0; i < hist_count; i++) s += hist[i];
    return s / hist_count;
}

static double hist_sigma() {
    if (hist_count < 2) return 0.0;
    double m = hist_mean();
    double s = 0.0;
    for (int i = 0; i < hist_count; i++) {
        double d = hist[i] - m;
        s += d * d;
    }
    return std::sqrt(s / hist_count);
}

static double smoothness(double sigma_us) {
    return 1.0 / (1.0 + sigma_us / 1000.0);
}

// ── CSV writer ───────────────────────────────────────────────────────
static void write_csv() {
    FILE* f = std::fopen("frames.csv", "w");
    if (!f) return;
    std::fprintf(f, "frame_number,delta_us,smoothness_score,ring_depth,layers\n");
    int start = (csv_count >= CSV_N) ? csv_idx : 0;
    int total = (csv_count >= CSV_N) ? CSV_N  : csv_count;
    for (int i = 0; i < total; i++) {
        int idx = (start + i) % CSV_N;
        const auto& r = csv_buf[idx];
        std::fprintf(f, "%llu,%llu,%.6f,%d,%d\n",
                     r.frame_number, r.delta_us, r.smoothness,
                     r.decode_ring_depth, r.layers_active);
    }
    std::fclose(f);
}

// ── Sparkline ────────────────────────────────────────────────────────
static void draw_sparkline(int x, int y, int w, int h) {
    DrawRectangle(x, y, w, h, COL_SPARK_BG);
    if (hist_count < 2) return;
    double m = hist_mean();
    double max_dev = 1.0;
    for (int i = 0; i < hist_count; i++) {
        double dv = std::fabs(hist[i] - m);
        if (dv > max_dev) max_dev = dv;
    }
    int pts = (hist_count < w) ? hist_count : w;
    for (int i = 0; i < pts; i++) {
        int idx = (hist_idx - pts + i + HIST_N) % HIST_N;
        double norm = (hist[idx] - m) / max_dev;
        int py = y + h / 2 - static_cast<int>(norm * (h / 2 - 2));
        DrawPixel(x + i, py, COL_SPARK);
    }
    DrawLine(x, y + h / 2, x + w, y + h / 2, COL_SPARK_MID);
}

// ── GL texture helpers (single-channel) ──────────────────────────────
static unsigned int create_plane_texture(int w, int h) {
    unsigned int id = rlLoadTexture(nullptr, w, h, RL_PIXELFORMAT_UNCOMPRESSED_GRAYSCALE, 1);
    rlTextureParameters(id, RL_TEXTURE_MIN_FILTER, RL_TEXTURE_FILTER_LINEAR);
    rlTextureParameters(id, RL_TEXTURE_MAG_FILTER, RL_TEXTURE_FILTER_LINEAR);
    rlTextureParameters(id, RL_TEXTURE_WRAP_S, RL_TEXTURE_WRAP_CLAMP);
    rlTextureParameters(id, RL_TEXTURE_WRAP_T, RL_TEXTURE_WRAP_CLAMP);
    return id;
}

static void update_plane_texture(unsigned int id, const uint8_t* data, int stride, int w, int h) {
    // If stride == width we can upload directly; otherwise row-by-row copy
    if (stride == w) {
        rlUpdateTexture(id, 0, 0, w, h, RL_PIXELFORMAT_UNCOMPRESSED_GRAYSCALE, data);
    } else {
        // Need contiguous buffer
        uint8_t* tmp = new uint8_t[w * h];
        for (int y = 0; y < h; y++)
            std::memcpy(tmp + y * w, data + y * stride, w);
        rlUpdateTexture(id, 0, 0, w, h, RL_PIXELFORMAT_UNCOMPRESSED_GRAYSCALE, tmp);
        delete[] tmp;
    }
}

static void alloc_layer(LayerGPU& layer, int w, int h, bool alpha) {
    if (layer.allocated) {
        rlUnloadTexture(layer.tex_y);
        rlUnloadTexture(layer.tex_u);
        rlUnloadTexture(layer.tex_v);
        if (layer.has_alpha) rlUnloadTexture(layer.tex_a);
    }
    int uv_w = (w + 1) / 2;
    int uv_h = (h + 1) / 2;
    layer.tex_y = create_plane_texture(w, h);
    layer.tex_u = create_plane_texture(uv_w, uv_h);
    layer.tex_v = create_plane_texture(uv_w, uv_h);
    if (alpha) layer.tex_a = create_plane_texture(w, h);
    layer.width     = w;
    layer.height    = h;
    layer.has_alpha = alpha;
    layer.allocated = true;
}

static void free_layer(LayerGPU& layer) {
    if (!layer.allocated) return;
    rlUnloadTexture(layer.tex_y);
    rlUnloadTexture(layer.tex_u);
    rlUnloadTexture(layer.tex_v);
    if (layer.has_alpha) rlUnloadTexture(layer.tex_a);
    layer.allocated = false;
}

// ── Main ─────────────────────────────────────────────────────────────
int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "Usage: signo <video> [layer2] [layer3] [layer4]\n");
        return 1;
    }

    int num_layers = std::min(argc - 1, MAX_LAYERS);

#ifdef _WIN32
    timeBeginPeriod(1);
#endif

    InitWindow(WIN_W, WIN_H, "Signo");
    SetWindowState(FLAG_WINDOW_RESIZABLE);
    Image icon = {
        .data    = (void*)ICON_RGBA,
        .width   = ICON_WIDTH,
        .height  = ICON_HEIGHT,
        .mipmaps = 1,
        .format  = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8,
    };
    SetWindowIcon(icon);
    SetTargetFPS(60);

    // Load YUV shader from embedded strings
    Shader yuv_shader = LoadShaderFromMemory(YUV_VS, YUV_FS);
    int loc_tex_y   = GetShaderLocation(yuv_shader, "texture_y");
    int loc_tex_u   = GetShaderLocation(yuv_shader, "texture_u");
    int loc_tex_v   = GetShaderLocation(yuv_shader, "texture_v");
    int loc_tex_a   = GetShaderLocation(yuv_shader, "texture_a");
    int loc_alpha   = GetShaderLocation(yuv_shader, "has_alpha");

    // Set sampler→slot bindings ONCE (SetShaderValue handles glUseProgram)
    int slot0 = 0, slot1 = 1, slot2 = 2, slot3 = 3;
    SetShaderValue(yuv_shader, loc_tex_y, &slot0, SHADER_UNIFORM_INT);
    SetShaderValue(yuv_shader, loc_tex_u, &slot1, SHADER_UNIFORM_INT);
    SetShaderValue(yuv_shader, loc_tex_v, &slot2, SHADER_UNIFORM_INT);
    SetShaderValue(yuv_shader, loc_tex_a, &slot3, SHADER_UNIFORM_INT);

    // Start decoder threads
    DecoderState decoders[MAX_LAYERS];
    LayerGPU     layers[MAX_LAYERS] = {};

    for (int i = 0; i < num_layers; i++) {
        decoders[i].start(argv[i + 1]);
    }

    prev_time = SteadyClock::now();

    while (!WindowShouldClose()) {
        // ─── Timing ──────────────────────────────────────────────
        auto now = SteadyClock::now();
        auto delta_us = std::chrono::duration_cast<std::chrono::microseconds>(now - prev_time).count();
        prev_time = now;

        hist[hist_idx] = static_cast<double>(delta_us);
        hist_idx = (hist_idx + 1) % HIST_N;
        if (hist_count < HIST_N) hist_count++;
        frame_count++;

        // ─── Input ───────────────────────────────────────────────
        if (IsKeyPressed(KEY_SPACE)) paused = !paused;
        if (IsKeyPressed(KEY_H))     show_hud = !show_hud;
        if (IsKeyPressed(KEY_L)) {
            for (int i = 0; i < num_layers; i++)
                decoders[i].looping.store(!decoders[i].looping.load());
        }

        // ─── Consume decoded frames (per-layer relative PTS sync) ─
        int total_ring_depth = 0;
        for (int i = 0; i < num_layers; i++) {
            total_ring_depth += decoders[i].ring.size();

            if (paused) continue;

            VideoFrame* vf = decoders[i].ring.peek();
            if (!vf) continue;

            // First frame or PTS discontinuity (loop): reset sync
            if (!layer_sync[i].established ||
                vf->pts_us < layer_sync[i].base_pts_us) {
                layer_sync[i].base_pts_us = vf->pts_us;
                layer_sync[i].base_wall   = now;
                layer_sync[i].established = true;
            }

            // Wall time elapsed since our sync point
            int64_t wall_elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(
                now - layer_sync[i].base_wall).count();
            int64_t target_pts = layer_sync[i].base_pts_us + wall_elapsed_us;

            // Consume frames until we catch up to target PTS
            while (vf && vf->pts_us <= target_pts) {
                int w = vf->width;
                int h = vf->height;
                bool alpha = vf->has_alpha;

                if (!layers[i].allocated || layers[i].width != w ||
                    layers[i].height != h || layers[i].has_alpha != alpha) {
                    alloc_layer(layers[i], w, h, alpha);
                }

                int uv_w = (w + 1) / 2;
                int uv_h = (h + 1) / 2;
                update_plane_texture(layers[i].tex_y, vf->data[0], vf->linesize[0], w, h);
                update_plane_texture(layers[i].tex_u, vf->data[1], vf->linesize[1], uv_w, uv_h);
                update_plane_texture(layers[i].tex_v, vf->data[2], vf->linesize[2], uv_w, uv_h);
                if (alpha && vf->data[3])
                    update_plane_texture(layers[i].tex_a, vf->data[3], vf->linesize[3], w, h);

                // Update sync reference to latest consumed frame
                layer_sync[i].base_pts_us = vf->pts_us;
                layer_sync[i].base_wall   = now;

                decoders[i].ring.pop();
                vf = decoders[i].ring.peek();
            }
        }

        // ─── Telemetry ──────────────────────────────────────────
        double sig  = hist_sigma();
        double smth = smoothness(sig);

        csv_buf[csv_idx] = {frame_count, static_cast<unsigned long long>(delta_us),
                            smth, total_ring_depth, num_layers};
        csv_idx = (csv_idx + 1) % CSV_N;
        if (csv_count < CSV_N) csv_count++;

        // ─── Draw ────────────────────────────────────────────────
        BeginDrawing();
        ClearBackground(COL_BG);

        // Draw video layers with YUV shader (back-to-front, alpha blended)
        for (int i = 0; i < num_layers; i++) {
            if (!layers[i].allocated) continue;

            // Flush Raylib's batch before we do raw GL multi-texture work
            rlDrawRenderBatchActive();

            // Enable alpha blending for compositing layers
            rlEnableColorBlend();
            rlSetBlendFactors(0x0302, 0x0303, 0x8006); // GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_FUNC_ADD
            rlSetBlendMode(RL_BLEND_CUSTOM);

            BeginShaderMode(yuv_shader);

            // Set per-layer has_alpha uniform
            int has_a = layers[i].has_alpha ? 1 : 0;
            SetShaderValue(yuv_shader, loc_alpha, &has_a, SHADER_UNIFORM_INT);

            // Bind texture units: Y=0, U=1, V=2, A=3
            rlActiveTextureSlot(1);
            rlEnableTexture(layers[i].tex_u);

            rlActiveTextureSlot(2);
            rlEnableTexture(layers[i].tex_v);

            if (layers[i].has_alpha) {
                rlActiveTextureSlot(3);
                rlEnableTexture(layers[i].tex_a);
            }

            rlActiveTextureSlot(0);
            rlEnableTexture(layers[i].tex_y);

            // Compute letterbox quad
            int win_w = GetScreenWidth(), win_h = GetScreenHeight();
            float scale = std::min((float)win_w / layers[i].width,
                                   (float)win_h / layers[i].height);
            float dw = layers[i].width * scale;
            float dh = layers[i].height * scale;
            float dx = (win_w - dw) / 2.0f;
            float dy = (win_h - dh) / 2.0f;

            // Draw quad directly via rlgl (bypasses Raylib batch, preserves multi-texture)
            rlSetTexture(layers[i].tex_y);
            rlBegin(RL_QUADS);
                rlColor4ub(255, 255, 255, 255);
                rlTexCoord2f(0.0f, 0.0f); rlVertex2f(dx, dy);
                rlTexCoord2f(0.0f, 1.0f); rlVertex2f(dx, dy + dh);
                rlTexCoord2f(1.0f, 1.0f); rlVertex2f(dx + dw, dy + dh);
                rlTexCoord2f(1.0f, 0.0f); rlVertex2f(dx + dw, dy);
            rlEnd();
            rlDrawRenderBatchActive();  // flush immediately so GL state is applied

            // Unbind extra texture slots
            rlActiveTextureSlot(3);
            rlDisableTexture();
            rlActiveTextureSlot(2);
            rlDisableTexture();
            rlActiveTextureSlot(1);
            rlDisableTexture();
            rlActiveTextureSlot(0);

            EndShaderMode();
        }

        // ─── HUD overlay ─────────────────────────────────────────
        if (show_hud) {
            char buf[256];
            std::snprintf(buf, sizeof(buf), "Frame: %llu us", (unsigned long long)delta_us);
            DrawText(buf, 10, 10, 16, COL_TEXT);

            std::snprintf(buf, sizeof(buf), "sigma: %.1f us  smooth: %.4f", sig, smth);
            DrawText(buf, 10, 30, 16, COL_TEXT);

            std::snprintf(buf, sizeof(buf), "Ring: %d  Layers: %d  Frames: %llu",
                          total_ring_depth, num_layers, frame_count);
            DrawText(buf, 10, 50, 16, COL_TEXT);

            if (decoders[0].vid_width.load() > 0) {
                std::snprintf(buf, sizeof(buf), "Video: %dx%d @ %.1f fps  (%.1fs)",
                              decoders[0].vid_width.load(), decoders[0].vid_height.load(),
                              decoders[0].fps.load(), decoders[0].duration_sec.load());
                DrawText(buf, 10, 70, 16, COL_TEXT);
            }

            if (paused) DrawText("PAUSED", GetScreenWidth() - 120, 10, 20, COL_WARN);

            draw_sparkline(10, 95, HIST_N, 50);
        }

        EndDrawing();
    }

    // Cleanup
    for (int i = 0; i < num_layers; i++) {
        decoders[i].stop();
        free_layer(layers[i]);
    }
    UnloadShader(yuv_shader);
    write_csv();
    CloseWindow();

#ifdef _WIN32
    timeEndPeriod(1);
#endif
    return 0;
}
