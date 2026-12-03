// ============================================================================
//  Swan3DRenderer.h  -  Project SWAN : holographic 3D HUD (OpenGL 3.3 core)
//
//  Scenes
//    Core           a J.A.R.V.I.S.-style volumetric core: shaded plasma sphere with
//                   Fresnel rim glow + specular + hologram grid, three nested gyroscopic
//                   containment rings (depth-shaded, occluded by the core), a tick ring,
//                   orbiting telemetry nodes (CPU / RAM / disk), spokes, a volumetric
//                   particle field and a bloom halo.  Audio-reactive: live microphone level
//                   displaces the core surface and pulses the rings; CPU/RAM drive spin
//                   speed, node size and glow.
//    Constellation  the Cygnus (Northern Cross) constellation suspended in deep space, with
//                   an optional user graph (SWAN's DependencyGraph) embedded among the stars.
//                   Mouse orbit + wheel zoom.
//
//  * Every function newer than OpenGL 1.1 is loaded through glfwGetProcAddress and called via
//    the p*_ pointers (pUseProgram_, pUniform1f_, pBindVertexArray_ ...). No raw glUseProgram /
//    glUniform* / glBindVertexArray: MSVC's opengl32.lib only exports GL 1.1.
//  * No platform headers besides GLFW, so the renderer is testable headlessly (Mesa).
//  * Colours: AMOLED black #07070B, Neon Cyan #00F0FF, Crimson #FF0055.
// ============================================================================
#pragma once

#include <GLFW/glfw3.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace swan::gfx {

// ---------------------------------------------------------------------------
//  Minimal math (column-major, right-handed, like OpenGL)
// ---------------------------------------------------------------------------
struct Vec3 {
    float x = 0, y = 0, z = 0;
};
inline Vec3 operator+(Vec3 a, Vec3 b) {
    return {a.x + b.x, a.y + b.y, a.z + b.z};
}
inline Vec3 operator-(Vec3 a, Vec3 b) {
    return {a.x - b.x, a.y - b.y, a.z - b.z};
}
inline Vec3 operator*(Vec3 a, float s) {
    return {a.x * s, a.y * s, a.z * s};
}
inline float dot(Vec3 a, Vec3 b) {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}
inline Vec3 cross(Vec3 a, Vec3 b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
inline float length(Vec3 a) {
    return std::sqrt(dot(a, a));
}
inline Vec3 normalize(Vec3 a) {
    const float l = length(a);
    return l > 1e-8f ? a * (1.0f / l) : Vec3{0, 0, 0};
}

struct Mat4 {
    float m[16];
    static Mat4 identity() {
        Mat4 r{};
        r.m[0] = r.m[5] = r.m[10] = r.m[15] = 1.0f;
        return r;
    }
    float& at(int row, int col) { return m[col * 4 + row]; }
    float at(int row, int col) const { return m[col * 4 + row]; }
    Mat4 operator*(const Mat4& b) const {
        Mat4 r{};
        for (int c = 0; c < 4; ++c)
            for (int rw = 0; rw < 4; ++rw) {
                float s = 0;
                for (int k = 0; k < 4; ++k)
                    s += at(rw, k) * b.at(k, c);
                r.at(rw, c) = s;
            }
        return r;
    }
    static Mat4 perspective(float fovyRad, float aspect, float zn, float zf) {
        Mat4 r{};
        const float f = 1.0f / std::tan(fovyRad * 0.5f);
        r.at(0, 0)    = f / aspect;
        r.at(1, 1)    = f;
        r.at(2, 2)    = (zf + zn) / (zn - zf);
        r.at(2, 3)    = (2.0f * zf * zn) / (zn - zf);
        r.at(3, 2)    = -1.0f;
        return r;
    }
    static Mat4 lookAt(Vec3 eye, Vec3 center, Vec3 up) {
        const Vec3 f = normalize(center - eye);
        const Vec3 s = normalize(cross(f, up));
        const Vec3 u = cross(s, f);
        Mat4 r       = identity();
        r.at(0, 0)   = s.x;
        r.at(0, 1)   = s.y;
        r.at(0, 2)   = s.z;
        r.at(1, 0)   = u.x;
        r.at(1, 1)   = u.y;
        r.at(1, 2)   = u.z;
        r.at(2, 0)   = -f.x;
        r.at(2, 1)   = -f.y;
        r.at(2, 2)   = -f.z;
        r.at(0, 3)   = -dot(s, eye);
        r.at(1, 3)   = -dot(u, eye);
        r.at(2, 3)   = dot(f, eye);
        return r;
    }
    static Mat4 translate(Vec3 v) {
        Mat4 r     = identity();
        r.at(0, 3) = v.x;
        r.at(1, 3) = v.y;
        r.at(2, 3) = v.z;
        return r;
    }
    static Mat4 scale(float s) {
        Mat4 r     = identity();
        r.at(0, 0) = r.at(1, 1) = r.at(2, 2) = s;
        return r;
    }
    static Mat4 rotX(float a) {
        Mat4 r        = identity();
        const float c = std::cos(a), s = std::sin(a);
        r.at(1, 1) = c;
        r.at(1, 2) = -s;
        r.at(2, 1) = s;
        r.at(2, 2) = c;
        return r;
    }
    static Mat4 rotY(float a) {
        Mat4 r        = identity();
        const float c = std::cos(a), s = std::sin(a);
        r.at(0, 0) = c;
        r.at(0, 2) = s;
        r.at(2, 0) = -s;
        r.at(2, 2) = c;
        return r;
    }
    static Mat4 rotZ(float a) {
        Mat4 r        = identity();
        const float c = std::cos(a), s = std::sin(a);
        r.at(0, 0) = c;
        r.at(0, 1) = -s;
        r.at(1, 0) = s;
        r.at(1, 1) = c;
        return r;
    }
    Vec3 transformPoint(Vec3 p) const {
        return {at(0, 0) * p.x + at(0, 1) * p.y + at(0, 2) * p.z + at(0, 3),
                at(1, 0) * p.x + at(1, 1) * p.y + at(1, 2) * p.z + at(1, 3),
                at(2, 0) * p.x + at(2, 1) * p.y + at(2, 2) * p.z + at(2, 3)};
    }
};

// ---------------------------------------------------------------------------
//  Public data
// ---------------------------------------------------------------------------
enum class Scene : uint8_t { Core, Constellation };
enum class Mood : uint8_t { Idle, Listening, Hearing, Thinking, Speaking };

struct Rect {
    int x = 0, y = 0, w = 0, h = 0; // framebuffer pixels, origin bottom-left (OpenGL)
};

struct Frame {
    int fbWidth = 1280, fbHeight = 720; // framebuffer size
    float contentScale = 1.0f;          // framebuffer pixels per window unit (for project())
    Rect view;                          // 3D viewport (w == 0 -> whole framebuffer)
    float time = 0, dt = 0.016f;
    float audio = 0;                  // live mic level 0..1
    float cpu = 0, ram = 0, disk = 0; // 0..1
    float countdown = 1;              // 1 -> 0 over the 4.0 s silence window
    Scene scene     = Scene::Core;
    Mood mood       = Mood::Idle;
};

struct GraphNode {
    Vec3 pos;
    float r = 0, g = 0.94f, b = 1, size = 0.12f;
    bool alert = false; // e.g. uninstalled app with leftovers
};
struct GraphEdge {
    int a = 0, b = 0;
};

struct Star {
    const char* name;
    Vec3 pos;
    float size;
};

// ---------------------------------------------------------------------------
//  Renderer
// ---------------------------------------------------------------------------
class Renderer {
  public:
    Renderer() = default;
    ~Renderer() { shutdown(); }
    Renderer(const Renderer&)            = delete;
    Renderer& operator=(const Renderer&) = delete;

    // Needs a current OpenGL 3.3 core context. Returns false (see lastError()) if anything fails.
    bool init() {
        if (!loadFunctions())
            return false;
        if (!buildPrograms())
            return false;
        buildMeshes();
        buildParticleBuffers();
        pGenVertexArrays_(1, &dummyVao_);
        pGenVertexArrays_(1, &lineVao_);
        pGenBuffers_(1, &lineVbo_);
        pBindVertexArray_(lineVao_);
        pBindBuffer_(kArrayBuffer, lineVbo_);
        pEnableVertexAttribArray_(0);
        pVertexAttribPointer_(0, 3, GL_FLOAT, GL_FALSE, 7 * sizeof(float), reinterpret_cast<const void*>(0));
        pEnableVertexAttribArray_(1);
        pVertexAttribPointer_(1, 4, GL_FLOAT, GL_FALSE, 7 * sizeof(float),
                              reinterpret_cast<const void*>(3 * sizeof(float)));
        pBindVertexArray_(0);
        ready_ = true;
        return true;
    }

    void shutdown() {
        if (!ready_)
            return;
        for (Mesh* m : {&sphere_, &torus_}) {
            pDeleteBuffers_(1, &m->vbo);
            pDeleteBuffers_(1, &m->ebo);
            pDeleteVertexArrays_(1, &m->vao);
        }
        for (Points* p : {&dust_, &stars_}) {
            pDeleteBuffers_(1, &p->vbo);
            pDeleteVertexArrays_(1, &p->vao);
        }
        pDeleteBuffers_(1, &lineVbo_);
        pDeleteVertexArrays_(1, &lineVao_);
        pDeleteVertexArrays_(1, &dummyVao_);
        for (Prog* p : {&meshProg_, &pointProg_, &lineProg_, &bgProg_})
            pDeleteProgram_(p->id);
        ready_ = false;
    }

    bool ready() const { return ready_; }
    const std::string& lastError() const { return error_; }

    // ---- camera interaction (pixels of mouse drag, wheel notches) ------------------------------
    void orbit(Scene s, float dxPixels, float dyPixels) {
        Camera& c = cam(s);
        c.yawT -= dxPixels * 0.0065f;
        c.pitchT = std::max(-1.35f, std::min(1.35f, c.pitchT + dyPixels * 0.0065f));
        c.idle   = 0;
    }
    void zoom(Scene s, float wheel) {
        Camera& c = cam(s);
        c.distT   = std::max(c.minDist, std::min(c.maxDist, c.distT * std::exp(-wheel * 0.11f)));
        c.idle    = 0;
    }
    void resetCamera(Scene s) { cam(s) = defaultCamera(s); }

    // ---- constellation data ------------------------------------------------------------------------
    void setConstellationGraph(std::vector<GraphNode> nodes, std::vector<GraphEdge> edges) {
        graphNodes_ = std::move(nodes);
        graphEdges_ = std::move(edges);
    }
    static const std::array<Star, 5>& cygnusStars() {
        static const std::array<Star, 5> s = {{{"Deneb", {0.0f, 2.35f, 0.0f}, 0.30f},
                                               {"Sadr", {0.0f, 0.35f, 0.25f}, 0.24f},
                                               {"Albireo", {0.0f, -2.55f, -0.15f}, 0.20f},
                                               {"Gienah", {-1.95f, 0.75f, -0.20f}, 0.19f},
                                               {"Delta Cygni", {1.95f, 0.55f, 0.15f}, 0.17f}}};
        return s;
    }

    // World -> window coordinates (top-left origin, in window units). false when behind the camera.
    bool project(Scene s, const Vec3& world, float& sx, float& sy) const {
        (void)s;
        const float x = vp_.at(0, 0) * world.x + vp_.at(0, 1) * world.y + vp_.at(0, 2) * world.z + vp_.at(0, 3);
        const float y = vp_.at(1, 0) * world.x + vp_.at(1, 1) * world.y + vp_.at(1, 2) * world.z + vp_.at(1, 3);
        const float w = vp_.at(3, 0) * world.x + vp_.at(3, 1) * world.y + vp_.at(3, 2) * world.z + vp_.at(3, 3);
        if (w <= 0.001f)
            return false;
        const float nx = x / w, ny = y / w;
        const float px = lastView_.x + (nx * 0.5f + 0.5f) * static_cast<float>(lastView_.w);
        const float py = lastView_.y + (ny * 0.5f + 0.5f) * static_cast<float>(lastView_.h);
        sx             = px / lastScale_;
        sy             = (static_cast<float>(lastFbH_) - py) / lastScale_;
        return true;
    }
    float cameraDistance(Scene s) const { return (s == Scene::Core ? coreCam_ : starCam_).dist; }

    // =========================================================================================
    //  render
    // =========================================================================================
    void render(const Frame& f) {
        if (!ready_)
            return;
        Rect v = f.view;
        if (v.w <= 0 || v.h <= 0)
            v = {0, 0, f.fbWidth, f.fbHeight};
        lastView_  = v;
        lastScale_ = f.contentScale > 0 ? f.contentScale : 1.0f;
        lastFbH_   = f.fbHeight;

        // smoothed inputs
        const float k = f.audio > audio_ ? 0.55f : 0.09f;
        audio_ += (f.audio - audio_) * k;
        cpu_ += (f.cpu - cpu_) * 0.06f;
        ram_ += (f.ram - ram_) * 0.06f;
        disk_ += (f.disk - disk_) * 0.06f;
        t_ = f.time;
        spin_ += f.dt * (0.45f + 1.6f * cpu_);

        Camera& c = cam(f.scene);
        c.idle += f.dt;
        if (c.idle > 4.0f)
            c.yawT += f.dt * 0.07f; // slow cinematic drift when untouched
        c.yaw += (c.yawT - c.yaw) * std::min(1.0f, f.dt * 9.0f);
        c.pitch += (c.pitchT - c.pitch) * std::min(1.0f, f.dt * 9.0f);
        c.dist += (c.distT - c.dist) * std::min(1.0f, f.dt * 7.0f);

        const float aspect0 = static_cast<float>(v.w) / static_cast<float>(std::max(1, v.h));
        const float fit =
            (f.scene == Scene::Core) ? std::max(1.0f, 1.0f / aspect0) : std::max(1.0f, 1.1f / aspect0);
        const Vec3 eye     = {c.dist * fit * std::cos(c.pitch) * std::sin(c.yaw), c.dist * fit * std::sin(c.pitch),
                              c.dist * fit * std::cos(c.pitch) * std::cos(c.yaw)};
        const float aspect = static_cast<float>(v.w) / static_cast<float>(std::max(1, v.h));
        const Mat4 proj    = Mat4::perspective(kFov, aspect, 0.1f, 80.0f);
        const Mat4 view    = Mat4::lookAt(eye, {0, 0, 0}, {0, 1, 0});
        vp_                = proj * view;
        const float pxPerUnit = static_cast<float>(v.h) * 0.5f / std::tan(kFov * 0.5f);

        // mood colours
        Vec3 main   = {0.0f, 0.94f, 1.0f};
        Vec3 accent = {0.0f, 0.55f, 1.0f};
        switch (f.mood) {
        case Mood::Hearing:
            main   = {0.55f, 1.0f, 1.0f};
            accent = {0.0f, 0.94f, 1.0f};
            break;
        case Mood::Thinking:
            main   = {0.55f, 0.45f, 1.0f};
            accent = {0.0f, 0.94f, 1.0f};
            break;
        case Mood::Speaking:
            main   = {1.0f, 0.2f, 0.45f};
            accent = {0.0f, 0.94f, 1.0f};
            break;
        default:
            break;
        }

        // ---- background (full window) ----------------------------------------------------------
        glViewport(0, 0, f.fbWidth, f.fbHeight);
        glClearColor(0.0275f, 0.0275f, 0.0431f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_BLEND);
        pUseProgram_(bgProg_.id);
        pUniform2f_(bgProg_.loc("uRes"), static_cast<float>(f.fbWidth), static_cast<float>(f.fbHeight));
        pUniform1f_(bgProg_.loc("uTime"), t_);
        pUniform3f_(bgProg_.loc("uTint"), main.x, main.y, main.z);
        pUniform2f_(bgProg_.loc("uCenter"), (v.x + v.w * 0.5f) / static_cast<float>(f.fbWidth),
                    (v.y + v.h * 0.5f) / static_cast<float>(f.fbHeight));
        pBindVertexArray_(dummyVao_);
        glDrawArrays(GL_TRIANGLES, 0, 3);

        // ---- 3D scene --------------------------------------------------------------------------
        glViewport(v.x, v.y, v.w, v.h);
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_LEQUAL);
        glEnable(kProgramPointSize);
        if (f.scene == Scene::Core)
            drawCore(f, eye, pxPerUnit, main, accent);
        else
            drawConstellation(f, eye, pxPerUnit, main, accent);

        glDepthMask(GL_TRUE);
        glDisable(GL_BLEND);
        glDisable(GL_DEPTH_TEST);
        pBindVertexArray_(0);
        pUseProgram_(0);
        glViewport(0, 0, f.fbWidth, f.fbHeight);
    }

  private:
    // ---- GL constants newer than 1.1 (own names: never collide with system headers) ----------------
    static constexpr unsigned kArrayBuffer = 0x8892, kElementArrayBuffer = 0x8893, kStaticDraw = 0x88E4,
                              kDynamicDraw = 0x88E8, kVertexShader = 0x8B31, kFragmentShader = 0x8B30,
                              kCompileStatus = 0x8B81, kLinkStatus = 0x8B82, kInfoLogLength = 0x8B84,
                              kProgramPointSize = 0x8642;
    static constexpr float kFov                 = 0.7853982f; // 45 degrees

    // ---- function pointers (loaded through glfwGetProcAddress) ---------------------------------------
    using PFN_CreateShader            = unsigned(APIENTRY*)(unsigned);
    using PFN_ShaderSource            = void(APIENTRY*)(unsigned, int, const char* const*, const int*);
    using PFN_CompileShader           = void(APIENTRY*)(unsigned);
    using PFN_GetShaderiv             = void(APIENTRY*)(unsigned, unsigned, int*);
    using PFN_GetShaderInfoLog        = void(APIENTRY*)(unsigned, int, int*, char*);
    using PFN_DeleteShader            = void(APIENTRY*)(unsigned);
    using PFN_CreateProgram           = unsigned(APIENTRY*)();
    using PFN_AttachShader            = void(APIENTRY*)(unsigned, unsigned);
    using PFN_LinkProgram             = void(APIENTRY*)(unsigned);
    using PFN_GetProgramiv            = void(APIENTRY*)(unsigned, unsigned, int*);
    using PFN_GetProgramInfoLog       = void(APIENTRY*)(unsigned, int, int*, char*);
    using PFN_UseProgram              = void(APIENTRY*)(unsigned);
    using PFN_DeleteProgram           = void(APIENTRY*)(unsigned);
    using PFN_GetUniformLocation      = int(APIENTRY*)(unsigned, const char*);
    using PFN_Uniform1f               = void(APIENTRY*)(int, float);
    using PFN_Uniform2f               = void(APIENTRY*)(int, float, float);
    using PFN_Uniform3f               = void(APIENTRY*)(int, float, float, float);
    using PFN_Uniform4f               = void(APIENTRY*)(int, float, float, float, float);
    using PFN_Uniform1i               = void(APIENTRY*)(int, int);
    using PFN_UniformMatrix4fv        = void(APIENTRY*)(int, int, unsigned char, const float*);
    using PFN_GenVertexArrays         = void(APIENTRY*)(int, unsigned*);
    using PFN_BindVertexArray         = void(APIENTRY*)(unsigned);
    using PFN_DeleteVertexArrays      = void(APIENTRY*)(int, const unsigned*);
    using PFN_GenBuffers              = void(APIENTRY*)(int, unsigned*);
    using PFN_BindBuffer              = void(APIENTRY*)(unsigned, unsigned);
    using PFN_BufferData              = void(APIENTRY*)(unsigned, std::ptrdiff_t, const void*, unsigned);
    using PFN_DeleteBuffers           = void(APIENTRY*)(int, const unsigned*);
    using PFN_EnableVertexAttribArray = void(APIENTRY*)(unsigned);
    using PFN_VertexAttribPointer     = void(APIENTRY*)(unsigned, int, unsigned, unsigned char, int, const void*);

    PFN_CreateShader pCreateShader_   = nullptr;
    PFN_ShaderSource pShaderSource_   = nullptr;
    PFN_CompileShader pCompileShader_ = nullptr;
    PFN_GetShaderiv pGetShaderiv_     = nullptr;
    PFN_GetShaderInfoLog pGetShaderInfoLog_               = nullptr;
    PFN_DeleteShader pDeleteShader_                       = nullptr;
    PFN_CreateProgram pCreateProgram_                     = nullptr;
    PFN_AttachShader pAttachShader_                       = nullptr;
    PFN_LinkProgram pLinkProgram_                         = nullptr;
    PFN_GetProgramiv pGetProgramiv_                       = nullptr;
    PFN_GetProgramInfoLog pGetProgramInfoLog_             = nullptr;
    PFN_UseProgram pUseProgram_                           = nullptr;
    PFN_DeleteProgram pDeleteProgram_                     = nullptr;
    PFN_GetUniformLocation pGetUniformLocation_           = nullptr;
    PFN_Uniform1f pUniform1f_                             = nullptr;
    PFN_Uniform2f pUniform2f_                             = nullptr;
    PFN_Uniform3f pUniform3f_                             = nullptr;
    PFN_Uniform4f pUniform4f_                             = nullptr;
    PFN_Uniform1i pUniform1i_                             = nullptr;
    PFN_UniformMatrix4fv pUniformMatrix4fv_               = nullptr;
    PFN_GenVertexArrays pGenVertexArrays_                 = nullptr;
    PFN_BindVertexArray pBindVertexArray_                 = nullptr;
    PFN_DeleteVertexArrays pDeleteVertexArrays_           = nullptr;
    PFN_GenBuffers pGenBuffers_                           = nullptr;
    PFN_BindBuffer pBindBuffer_                           = nullptr;
    PFN_BufferData pBufferData_                           = nullptr;
    PFN_DeleteBuffers pDeleteBuffers_                     = nullptr;
    PFN_EnableVertexAttribArray pEnableVertexAttribArray_ = nullptr;
    PFN_VertexAttribPointer pVertexAttribPointer_         = nullptr;

    template <class T> bool load(T& fn, const char* name) {
        fn = reinterpret_cast<T>(glfwGetProcAddress(name));
        if (!fn) {
            error_ = std::string("OpenGL function missing: ") + name + " (a 3.3 core context is required)";
            return false;
        }
        return true;
    }

    bool loadFunctions() {
#define SWAN_LOAD(fn, name)                                                                                       \
    if (!load(fn, name))                                                                                          \
        return false;
        SWAN_LOAD(pCreateShader_, "glCreateShader")
        SWAN_LOAD(pShaderSource_, "glShaderSource")
        SWAN_LOAD(pCompileShader_, "glCompileShader")
        SWAN_LOAD(pGetShaderiv_, "glGetShaderiv")
        SWAN_LOAD(pGetShaderInfoLog_, "glGetShaderInfoLog")
        SWAN_LOAD(pDeleteShader_, "glDeleteShader")
        SWAN_LOAD(pCreateProgram_, "glCreateProgram")
        SWAN_LOAD(pAttachShader_, "glAttachShader")
        SWAN_LOAD(pLinkProgram_, "glLinkProgram")
        SWAN_LOAD(pGetProgramiv_, "glGetProgramiv")
        SWAN_LOAD(pGetProgramInfoLog_, "glGetProgramInfoLog")
        SWAN_LOAD(pUseProgram_, "glUseProgram")
        SWAN_LOAD(pDeleteProgram_, "glDeleteProgram")
        SWAN_LOAD(pGetUniformLocation_, "glGetUniformLocation")
        SWAN_LOAD(pUniform1f_, "glUniform1f")
        SWAN_LOAD(pUniform2f_, "glUniform2f")
        SWAN_LOAD(pUniform3f_, "glUniform3f")
        SWAN_LOAD(pUniform4f_, "glUniform4f")
        SWAN_LOAD(pUniform1i_, "glUniform1i")
        SWAN_LOAD(pUniformMatrix4fv_, "glUniformMatrix4fv")
        SWAN_LOAD(pGenVertexArrays_, "glGenVertexArrays")
        SWAN_LOAD(pBindVertexArray_, "glBindVertexArray")
        SWAN_LOAD(pDeleteVertexArrays_, "glDeleteVertexArrays")
        SWAN_LOAD(pGenBuffers_, "glGenBuffers")
        SWAN_LOAD(pBindBuffer_, "glBindBuffer")
        SWAN_LOAD(pBufferData_, "glBufferData")
        SWAN_LOAD(pDeleteBuffers_, "glDeleteBuffers")
        SWAN_LOAD(pEnableVertexAttribArray_, "glEnableVertexAttribArray")
        SWAN_LOAD(pVertexAttribPointer_, "glVertexAttribPointer")
#undef SWAN_LOAD
        return true;
    }

    // ---- programs ----------------------------------------------------------------------------------
    struct Prog {
        unsigned id = 0;
        mutable std::unordered_map<std::string, int> uniforms;
        PFN_GetUniformLocation getLoc = nullptr;
        int loc(const char* name) const {
            auto it = uniforms.find(name);
            if (it != uniforms.end())
                return it->second;
            const int l    = getLoc(id, name);
            uniforms[name] = l;
            return l;
        }
    };

    bool compile(unsigned type, const char* src, unsigned& out, const char* what) {
        out = pCreateShader_(type);
        pShaderSource_(out, 1, &src, nullptr);
        pCompileShader_(out);
        int ok = 0;
        pGetShaderiv_(out, kCompileStatus, &ok);
        if (ok)
            return true;
        int len = 0;
        pGetShaderiv_(out, kInfoLogLength, &len);
        std::string log(static_cast<size_t>(std::max(len, 1)), '\0');
        pGetShaderInfoLog_(out, len, nullptr, log.data());
        error_ = std::string("Shader compile error (") + what + "): " + log;
        return false;
    }

    bool makeProgram(Prog& p, const char* vs, const char* fs, const char* name) {
        unsigned v = 0, f = 0;
        if (!compile(kVertexShader, vs, v, name) || !compile(kFragmentShader, fs, f, name))
            return false;
        p.id = pCreateProgram_();
        pAttachShader_(p.id, v);
        pAttachShader_(p.id, f);
        pLinkProgram_(p.id);
        int ok = 0;
        pGetProgramiv_(p.id, kLinkStatus, &ok);
        pDeleteShader_(v);
        pDeleteShader_(f);
        if (!ok) {
            int len = 0;
            pGetProgramiv_(p.id, kInfoLogLength, &len);
            std::string log(static_cast<size_t>(std::max(len, 1)), '\0');
            pGetProgramInfoLog_(p.id, len, nullptr, log.data());
            error_ = std::string("Shader link error (") + name + "): " + log;
            return false;
        }
        p.getLoc = pGetUniformLocation_;
        return true;
    }

    // ---- GLSL ----------------------------------------------------------------------------------------
    static const char* noiseGlsl() {
        return R"GLSL(
float hash3(vec3 p){ p = fract(p*0.3183099 + vec3(0.1,0.2,0.3)); p *= 17.0; return fract(p.x*p.y*p.z*(p.x+p.y+p.z)); }
float vnoise(vec3 x){
  vec3 i = floor(x), f = fract(x); f = f*f*(3.0-2.0*f);
  return mix(mix(mix(hash3(i+vec3(0,0,0)),hash3(i+vec3(1,0,0)),f.x), mix(hash3(i+vec3(0,1,0)),hash3(i+vec3(1,1,0)),f.x), f.y),
             mix(mix(hash3(i+vec3(0,0,1)),hash3(i+vec3(1,0,1)),f.x), mix(hash3(i+vec3(0,1,1)),hash3(i+vec3(1,1,1)),f.x), f.y), f.z);
}
)GLSL";
    }

    bool buildPrograms() {
        const std::string noise  = noiseGlsl();

        const std::string meshVs = std::string(R"GLSL(#version 330 core
layout(location=0) in vec3 aPos;
layout(location=1) in vec3 aNormal;
layout(location=2) in vec2 aUV;
uniform mat4 uVP;
uniform mat4 uModel;
uniform float uTime;
uniform float uDisp;
uniform float uAudio;
uniform float uAudioAmt;
out vec3 vWorld;
out vec3 vNormal;
out vec2 vUV;
out vec3 vObj;
)GLSL") + noise + R"GLSL(
void main(){
  float n = vnoise(aPos*3.0 + vec3(uTime*0.6));
  float d = uDisp*(n-0.5)*2.0 + uAudioAmt*uAudio*0.16*(vnoise(aPos*7.0 + vec3(uTime*3.0)) - 0.35);
  vec3 p = aPos + aNormal*d;
  vec4 w = uModel*vec4(p,1.0);
  vWorld = w.xyz;
  vNormal = mat3(uModel)*aNormal;
  vUV = aUV;
  vObj = aPos;
  gl_Position = uVP*w;
}
)GLSL";

        const std::string meshFs = std::string(R"GLSL(#version 330 core
in vec3 vWorld;
in vec3 vNormal;
in vec2 vUV;
in vec3 vObj;
out vec4 frag;
uniform vec3 uCam;
uniform float uTime;
uniform vec3 uColor;
uniform vec3 uAccent;
uniform float uAlpha;
uniform float uRim;
uniform float uTicks;
uniform float uGrid;
uniform float uEmissive;
uniform float uAudio;
uniform float uOpaque;
)GLSL") + noise + R"GLSL(
void main(){
  vec3 N = normalize(vNormal);
  vec3 V = normalize(uCam - vWorld);
  if(!gl_FrontFacing) N = -N;
  float ndv = max(dot(N,V), 0.0);
  float fres = pow(1.0 - ndv, 3.0);
  vec3 L = normalize(vec3(0.55, 0.85, 0.6));
  float diff = max(dot(N,L), 0.0);
  vec3 H = normalize(L + V);
  float spec = pow(max(dot(N,H), 0.0), 56.0);
  vec3 col = uColor*(0.06 + 0.42*diff);
  if(uGrid > 0.0){
    vec2 g = abs(fract(vUV*vec2(28.0, 14.0)) - 0.5);
    float line = 1.0 - smoothstep(0.0, 0.055, min(g.x, g.y));
    col += uAccent*line*uGrid*(0.35 + 0.65*fres);
  }
  float pl = vnoise(vObj*4.0 + vec3(0.0, uTime*0.8, 0.0))*0.6 + vnoise(vObj*9.0 - vec3(uTime*1.3))*0.4;
  col += uColor*pl*uEmissive*(0.45 + 0.9*uAudio);
  float tick = 1.0;
  if(uTicks > 0.0){ float t = fract(vUV.x*uTicks); tick = mix(1.0, step(0.38, t)*0.85 + 0.15, 0.9); }
  col *= tick;
  col += uAccent*fres*uRim*0.45 + vec3(1.0)*spec*0.22;
  col *= 0.93 + 0.07*sin(vWorld.y*85.0 - uTime*5.0);
  if(uOpaque > 0.5) col *= mix(0.45, 1.15, smoothstep(0.0, 0.9, 1.0 - ndv + 0.35*diff));
  float a = (uOpaque > 0.5) ? 1.0 : clamp(uAlpha*(0.30 + 0.80*fres + 0.35*tick*diff), 0.0, 1.0);
  col = vec3(1.0) - exp(-col*1.15);   // filmic-ish tone map: no more blown-out white
  frag = vec4(col, a);
}
)GLSL";

        const char* pointVs      = R"GLSL(#version 330 core
layout(location=0) in vec4 aPosSeed;
uniform mat4 uVP;
uniform float uTime;
uniform float uSize;
uniform float uPxPerUnit;
uniform float uAudio;
uniform int uMode;
uniform float uFadeNear;
uniform float uFadeFar;
out float vSeed;
out float vFade;
void main(){
  vec3 p = aPosSeed.xyz;
  float s = aPosSeed.w;
  if(uMode == 0){
    float ang = uTime*(0.04 + 0.09*s);
    float c = cos(ang), sn = sin(ang);
    p = vec3(c*p.x - sn*p.z, p.y + sin(uTime*0.35 + s*40.0)*0.06, sn*p.x + c*p.z);
    p *= 1.0 + uAudio*0.28*(0.4 + s);
  }
  vec4 clip = uVP*vec4(p, 1.0);
  gl_Position = clip;
  float dist = max(clip.w, 0.01);
  gl_PointSize = clamp(uSize*(0.55 + 0.9*s)*uPxPerUnit/dist, 1.0, 72.0);
  vSeed = s;
  vFade = 1.0 - smoothstep(uFadeNear, uFadeFar, dist);
}
)GLSL";

        const char* pointFs      = R"GLSL(#version 330 core
in float vSeed;
in float vFade;
out vec4 frag;
uniform vec3 uColor;
uniform float uAlpha;
uniform float uTime;
uniform float uSharp;
void main(){
  vec2 d = gl_PointCoord - vec2(0.5);
  float r = length(d)*2.0;
  if(r > 1.0) discard;
  float core = exp(-r*r*uSharp);
  float halo = (1.0 - r)*0.30;
  float tw = 0.72 + 0.28*sin(uTime*(1.4 + vSeed*4.0) + vSeed*60.0);
  frag = vec4(uColor, (core + halo)*tw*uAlpha*vFade);
}
)GLSL";

        const char* lineVs       = R"GLSL(#version 330 core
layout(location=0) in vec3 aPos;
layout(location=1) in vec4 aCol;
uniform mat4 uVP;
out vec4 vCol;
void main(){ vCol = aCol; gl_Position = uVP*vec4(aPos, 1.0); }
)GLSL";
        const char* lineFs       = R"GLSL(#version 330 core
in vec4 vCol;
out vec4 frag;
void main(){ frag = vCol; }
)GLSL";

        const std::string bgVs   = R"GLSL(#version 330 core
void main(){
  vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
  gl_Position = vec4(p*2.0 - 1.0, 0.0, 1.0);
}
)GLSL";
        const std::string bgFs   = std::string(R"GLSL(#version 330 core
out vec4 frag;
uniform vec2 uRes;
uniform float uTime;
uniform vec3 uTint;
uniform vec2 uCenter;
)GLSL") + noise + R"GLSL(
void main(){
  vec2 uv = gl_FragCoord.xy/uRes;
  vec2 p = (uv - uCenter)*vec2(uRes.x/uRes.y, 1.0);
  float r = length(p);
  vec3 base = vec3(0.0275, 0.0275, 0.0431);
  float neb = vnoise(vec3(p*2.4, uTime*0.015))*0.6 + vnoise(vec3(p*5.0, uTime*0.02))*0.4;
  vec3 col = base + uTint*(0.07*exp(-r*2.4) + 0.030*neb*smoothstep(1.3, 0.0, r));
  vec2 q = (uv - 0.5)*vec2(uRes.x/uRes.y, 1.0);
  col *= 1.0 - 0.45*smoothstep(0.45, 1.25, length(q));
  frag = vec4(col, 1.0);
}
)GLSL";

        return makeProgram(meshProg_, meshVs.c_str(), meshFs.c_str(), "mesh") &&
               makeProgram(pointProg_, pointVs, pointFs, "points") &&
               makeProgram(lineProg_, lineVs, lineFs, "lines") &&
               makeProgram(bgProg_, bgVs.c_str(), bgFs.c_str(), "background");
    }

    // ---- geometry -----------------------------------------------------------------------------------------
    struct Mesh {
        unsigned vao = 0, vbo = 0, ebo = 0;
        int indexCount = 0;
    };
    struct Points {
        unsigned vao = 0, vbo = 0;
        int count = 0;
    };

    void upload(Mesh& m, const std::vector<float>& verts, const std::vector<unsigned>& idx) {
        pGenVertexArrays_(1, &m.vao);
        pGenBuffers_(1, &m.vbo);
        pGenBuffers_(1, &m.ebo);
        pBindVertexArray_(m.vao);
        pBindBuffer_(kArrayBuffer, m.vbo);
        pBufferData_(kArrayBuffer, static_cast<std::ptrdiff_t>(verts.size() * sizeof(float)), verts.data(),
                     kStaticDraw);
        pBindBuffer_(kElementArrayBuffer, m.ebo);
        pBufferData_(kElementArrayBuffer, static_cast<std::ptrdiff_t>(idx.size() * sizeof(unsigned)), idx.data(),
                     kStaticDraw);
        const int stride = 8 * static_cast<int>(sizeof(float));
        pEnableVertexAttribArray_(0);
        pVertexAttribPointer_(0, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<const void*>(0));
        pEnableVertexAttribArray_(1);
        pVertexAttribPointer_(1, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<const void*>(3 * sizeof(float)));
        pEnableVertexAttribArray_(2);
        pVertexAttribPointer_(2, 2, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<const void*>(6 * sizeof(float)));
        pBindVertexArray_(0);
        m.indexCount = static_cast<int>(idx.size());
    }

    void buildMeshes() {
        const float pi = 3.14159265358979f;
        { // UV sphere, radius 1
            const int stacks = 64, slices = 96;
            std::vector<float> v;
            std::vector<unsigned> idx;
            for (int i = 0; i <= stacks; ++i) {
                const float th = pi * static_cast<float>(i) / stacks;
                for (int j = 0; j <= slices; ++j) {
                    const float ph = 2.0f * pi * static_cast<float>(j) / slices;
                    const float x = std::sin(th) * std::cos(ph), y = std::cos(th), z = std::sin(th) * std::sin(ph);
                    v.insert(v.end(),
                             {x, y, z, x, y, z, static_cast<float>(j) / slices, static_cast<float>(i) / stacks});
                }
            }
            for (int i = 0; i < stacks; ++i)
                for (int j = 0; j < slices; ++j) {
                    const unsigned a = static_cast<unsigned>(i * (slices + 1) + j),
                                   b = a + static_cast<unsigned>(slices + 1);
                    idx.insert(idx.end(), {a, b, a + 1, a + 1, b, b + 1});
                }
            upload(sphere_, v, idx);
        }
        { // unit torus: major radius 1, minor radius kMinor (scaled by the caller through uModel), axis = Y
            const int major = 160, minor = 14;
            std::vector<float> v;
            std::vector<unsigned> idx;
            const float r = 0.045f;
            for (int i = 0; i <= major; ++i) {
                const float u = 2.0f * pi * static_cast<float>(i) / major;
                for (int j = 0; j <= minor; ++j) {
                    const float w  = 2.0f * pi * static_cast<float>(j) / minor;
                    const float cx = (1.0f + r * std::cos(w)) * std::cos(u),
                                cz = (1.0f + r * std::cos(w)) * std::sin(u), cy = r * std::sin(w);
                    const float nx = std::cos(w) * std::cos(u), nz = std::cos(w) * std::sin(u), ny = std::sin(w);
                    v.insert(v.end(), {cx, cy, cz, nx, ny, nz, static_cast<float>(i) / major,
                                       static_cast<float>(j) / minor});
                }
            }
            for (int i = 0; i < major; ++i)
                for (int j = 0; j < minor; ++j) {
                    const unsigned a = static_cast<unsigned>(i * (minor + 1) + j),
                                   b = a + static_cast<unsigned>(minor + 1);
                    idx.insert(idx.end(), {a, b, a + 1, a + 1, b, b + 1});
                }
            upload(torus_, v, idx);
        }
    }

    static float rnd(uint32_t& s) {
        s = s * 1664525u + 1013904223u;
        return static_cast<float>((s >> 8) & 0xFFFFFF) / 16777216.0f;
    }

    void buildParticleBuffers() {
        auto make = [&](Points& p, const std::vector<float>& data) {
            pGenVertexArrays_(1, &p.vao);
            pGenBuffers_(1, &p.vbo);
            pBindVertexArray_(p.vao);
            pBindBuffer_(kArrayBuffer, p.vbo);
            pBufferData_(kArrayBuffer, static_cast<std::ptrdiff_t>(data.size() * sizeof(float)), data.data(),
                         kStaticDraw);
            pEnableVertexAttribArray_(0);
            pVertexAttribPointer_(0, 4, GL_FLOAT, GL_FALSE, 4 * sizeof(float), reinterpret_cast<const void*>(0));
            pBindVertexArray_(0);
            p.count = static_cast<int>(data.size() / 4);
        };
        uint32_t seed = 0x5EED1234u;
        std::vector<float> dust;
        for (int i = 0; i < 2800; ++i) { // spherical shell, denser near the core
            const float u = rnd(seed) * 2.0f - 1.0f, a = rnd(seed) * 6.2831853f;
            const float rad = 2.3f + std::pow(rnd(seed), 1.7f) * 6.2f;
            const float s   = std::sqrt(std::max(0.0f, 1.0f - u * u));
            dust.insert(dust.end(), {rad * s * std::cos(a), rad * u * 0.85f, rad * s * std::sin(a), rnd(seed)});
        }
        make(dust_, dust);
        std::vector<float> stars;
        for (int i = 0; i < 1800; ++i) { // distant star field for the constellation scene
            const float u = rnd(seed) * 2.0f - 1.0f, a = rnd(seed) * 6.2831853f;
            const float rad = 14.0f + rnd(seed) * 22.0f;
            const float s   = std::sqrt(std::max(0.0f, 1.0f - u * u));
            stars.insert(stars.end(), {rad * s * std::cos(a), rad * u, rad * s * std::sin(a), rnd(seed)});
        }
        make(stars_, stars);
    }

    // ---- draw helpers ------------------------------------------------------------------------------------------
    void setMat(const Prog& p, const char* name, const Mat4& m) {
        pUniformMatrix4fv_(p.loc(name), 1, GL_FALSE, m.m);
    }

    void useMesh(const Vec3& eye) {
        pUseProgram_(meshProg_.id);
        setMat(meshProg_, "uVP", vp_);
        pUniform3f_(meshProg_.loc("uCam"), eye.x, eye.y, eye.z);
        pUniform1f_(meshProg_.loc("uTime"), t_);
        pUniform1f_(meshProg_.loc("uAudio"), audio_);
    }
    struct MeshStyle {
        Vec3 color, accent;
        float alpha = 1, rim = 1, ticks = 0, grid = 0, emissive = 0, disp = 0, audioAmt = 0;
        bool opaque = false;
    };
    void drawMesh(const Mesh& m, const Mat4& model, const MeshStyle& s) {
        setMat(meshProg_, "uModel", model);
        pUniform3f_(meshProg_.loc("uColor"), s.color.x, s.color.y, s.color.z);
        pUniform3f_(meshProg_.loc("uAccent"), s.accent.x, s.accent.y, s.accent.z);
        pUniform1f_(meshProg_.loc("uAlpha"), s.alpha);
        pUniform1f_(meshProg_.loc("uRim"), s.rim);
        pUniform1f_(meshProg_.loc("uTicks"), s.ticks);
        pUniform1f_(meshProg_.loc("uGrid"), s.grid);
        pUniform1f_(meshProg_.loc("uEmissive"), s.emissive);
        pUniform1f_(meshProg_.loc("uDisp"), s.disp);
        pUniform1f_(meshProg_.loc("uAudioAmt"), s.audioAmt);
        pUniform1f_(meshProg_.loc("uOpaque"), s.opaque ? 1.0f : 0.0f);
        pBindVertexArray_(m.vao);
        glDrawElements(GL_TRIANGLES, m.indexCount, GL_UNSIGNED_INT, nullptr);
    }

    void usePoints(float pxPerUnit, float size, Vec3 color, float alpha, int mode, float sharp, float fadeNear,
                   float fadeFar) {
        pUseProgram_(pointProg_.id);
        setMat(pointProg_, "uVP", vp_);
        pUniform1f_(pointProg_.loc("uTime"), t_);
        pUniform1f_(pointProg_.loc("uSize"), size);
        pUniform1f_(pointProg_.loc("uPxPerUnit"), pxPerUnit);
        pUniform1f_(pointProg_.loc("uAudio"), audio_);
        pUniform1i_(pointProg_.loc("uMode"), mode);
        pUniform3f_(pointProg_.loc("uColor"), color.x, color.y, color.z);
        pUniform1f_(pointProg_.loc("uAlpha"), alpha);
        pUniform1f_(pointProg_.loc("uSharp"), sharp);
        pUniform1f_(pointProg_.loc("uFadeNear"), fadeNear);
        pUniform1f_(pointProg_.loc("uFadeFar"), fadeFar);
    }
    void drawPoints(const Points& p) {
        pBindVertexArray_(p.vao);
        glDrawArrays(GL_POINTS, 0, p.count);
    }
    // Single glowing sprite (center halo, stars, nodes).
    void sprite(const Vec3& pos, float size, Vec3 color, float alpha, float pxPerUnit, float sharp = 5.0f) {
        const float d[4] = {pos.x, pos.y, pos.z, 0.5f};
        spriteBatch_.insert(spriteBatch_.end(), d, d + 4);
        pendingSprites_.push_back({size, color, alpha, sharp});
        (void)pxPerUnit;
    }
    struct SpriteStyle {
        float size;
        Vec3 color;
        float alpha, sharp;
    };
    void flushSprites(float pxPerUnit) {
        if (pendingSprites_.empty())
            return;
        // one tiny draw per sprite keeps per-sprite size/colour trivial (a few dozen at most)
        pBindVertexArray_(spriteVao_());
        pBindBuffer_(kArrayBuffer, spriteVbo_);
        for (size_t i = 0; i < pendingSprites_.size(); ++i) {
            const auto& st = pendingSprites_[i];
            usePoints(pxPerUnit, st.size, st.color, st.alpha, 1, st.sharp, 60.0f, 90.0f);
            pBufferData_(kArrayBuffer, 4 * sizeof(float), &spriteBatch_[i * 4], kDynamicDraw);
            glDrawArrays(GL_POINTS, 0, 1);
        }
        spriteBatch_.clear();
        pendingSprites_.clear();
    }
    unsigned spriteVao_() {
        if (!spriteVaoId_) {
            pGenVertexArrays_(1, &spriteVaoId_);
            pGenBuffers_(1, &spriteVbo_);
            pBindVertexArray_(spriteVaoId_);
            pBindBuffer_(kArrayBuffer, spriteVbo_);
            pBufferData_(kArrayBuffer, 4 * sizeof(float), nullptr, kDynamicDraw);
            pEnableVertexAttribArray_(0);
            pVertexAttribPointer_(0, 4, GL_FLOAT, GL_FALSE, 4 * sizeof(float), reinterpret_cast<const void*>(0));
        }
        return spriteVaoId_;
    }

    void drawLines(const std::vector<float>& verts /* x y z r g b a */, float width) {
        if (verts.empty())
            return;
        pUseProgram_(lineProg_.id);
        setMat(lineProg_, "uVP", vp_);
        pBindVertexArray_(lineVao_);
        pBindBuffer_(kArrayBuffer, lineVbo_);
        pBufferData_(kArrayBuffer, static_cast<std::ptrdiff_t>(verts.size() * sizeof(float)), verts.data(),
                     kDynamicDraw);
        glLineWidth(width);
        glDrawArrays(GL_LINES, 0, static_cast<int>(verts.size() / 7));
    }
    static void addLine(std::vector<float>& v, Vec3 a, Vec3 b, Vec3 c, float alpha) {
        v.insert(v.end(), {a.x, a.y, a.z, c.x, c.y, c.z, alpha, b.x, b.y, b.z, c.x, c.y, c.z, alpha});
    }

    // ---- the Core scene
    // ---------------------------------------------------------------------------------------------
    void drawCore(const Frame& f, const Vec3& eye, float pxPerUnit, Vec3 main, Vec3 accent) {
        const float pulse     = 1.0f + 0.05f * std::sin(t_ * 2.2) + audio_ * 0.18f;
        const float listening = (f.mood == Mood::Hearing) ? 1.0f : (f.mood == Mood::Listening ? 0.5f : 0.2f);

        // 1) volumetric particle field (additive, depth-tested, no depth write)
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE);
        glDepthMask(GL_FALSE);
        usePoints(pxPerUnit, 0.042f, {0.35f, 0.85f, 1.0f}, 0.72f, 0, 7.0f, 7.0f, 17.0f);
        drawPoints(dust_);
        usePoints(pxPerUnit, 0.068f, {0.58f, 0.42f, 1.0f}, 0.24f, 0, 4.5f, 8.0f, 19.0f);
        drawPoints(dust_);

        // 1b) bloom halo: drawn BEHIND the core so the sphere occludes its centre and only the glow around it
        // shows
        sprite({0, 0, 0}, 5.2f + audio_ * 2.2f, main, 0.26f + 0.22f * audio_, pxPerUnit, 2.6f);
        sprite({0, 0, 0}, 3.0f, accent, 0.16f, pxPerUnit, 3.4f);
        flushSprites(pxPerUnit);

        // 2) opaque plasma core (writes depth so rings are occluded correctly)
        glDepthMask(GL_TRUE);
        glDisable(GL_BLEND);
        useMesh(eye);
        MeshStyle core;
        core.color    = main * 0.30f;
        core.accent   = main;
        core.rim      = 1.35f;
        core.grid     = 0.45f;
        core.emissive = 0.26f + 0.24f * ram_;
        core.disp     = 0.03f + 0.02f * cpu_;
        core.audioAmt = 1.0f;
        core.opaque   = true;
        drawMesh(sphere_, Mat4::rotY(spin_ * 0.18f) * Mat4::scale(0.92f * pulse), core);

        // 3) glass shells + rings: additive, depth-tested, no depth write
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE);
        glDepthMask(GL_FALSE);
        MeshStyle shell;
        shell.color    = main * 0.25f;
        shell.accent   = accent;
        shell.alpha    = 0.55f;
        shell.rim      = 0.30f + audio_ * 0.25f;
        shell.grid     = 0.30f;
        shell.disp     = 0.02f;
        shell.audioAmt = 0.6f;
        drawMesh(sphere_, Mat4::rotY(-spin_ * 0.1f) * Mat4::scale(1.14f * pulse), shell);

        // nested gyroscope: each ring hangs on the previous one's axis
        const Mat4 gA = Mat4::rotX(spin_ * 0.55f);
        const Mat4 gB = gA * Mat4::rotY(spin_ * 0.42f + 0.9f);
        const Mat4 gC = gB * Mat4::rotZ(spin_ * 0.33f + 1.7f);
        struct Ring {
            Mat4 g;
            float radius, thickness, ticks, alpha;
            Vec3 color;
        };
        const float hot    = 0.55f + 0.45f * ram_;
        const Ring rings[] = {
            {gA, 1.55f, 0.42f, 0.0f, 0.80f, main},
            {gB, 1.88f, 0.34f, 0.0f, 0.70f, accent},
            {gC, 2.22f, 0.28f, 0.0f, 0.60f, main},
            {Mat4::rotY(spin_ * 0.12f) * Mat4::rotX(0.18f), 2.62f, 1.25f, 64.0f, 0.42f + 0.25f * listening,
             f.mood == Mood::Hearing && f.countdown < 1.0f ? Vec3{1.0f, 0.2f, 0.4f} : main},
            {Mat4::rotY(-spin_ * 0.07f) * Mat4::rotZ(0.35f), 3.10f, 0.26f, 0.0f, 0.28f * hot + 0.14f, accent},
        };
        for (const Ring& r : rings) {
            MeshStyle s;
            s.color    = r.color * 0.6f;
            s.accent   = r.color;
            s.alpha    = r.alpha;
            s.rim      = 1.3f;
            s.ticks    = r.ticks;
            s.emissive = 0.10f;
            drawMesh(torus_, r.g * Mat4::scale(r.radius) * Mat4::scale(1.0f) * scaleXYZ(1.0f, r.thickness, 1.0f),
                     s);
        }

        // 4) orbiting telemetry nodes (CPU = 4 on ring A/B, RAM = 4 on ring C/tick ring, disk = 2 on outer ring)
        struct Node {
            int ring;
            float phase, speed;
            float metric;
            Vec3 color;
        };
        const Node nodes[] = {
            {0, 0.0f, 0.9f, cpu_, {0.0f, 0.94f, 1.0f}},   {0, 3.1f, 0.9f, cpu_, {0.0f, 0.94f, 1.0f}},
            {1, 1.5f, -0.7f, cpu_, {0.0f, 0.94f, 1.0f}},  {1, 4.6f, -0.7f, cpu_, {0.0f, 0.94f, 1.0f}},
            {2, 0.6f, 0.55f, ram_, {0.55f, 0.45f, 1.0f}}, {2, 2.7f, 0.55f, ram_, {0.55f, 0.45f, 1.0f}},
            {2, 4.9f, 0.55f, ram_, {0.55f, 0.45f, 1.0f}}, {3, 1.0f, 0.35f, ram_, {0.55f, 0.45f, 1.0f}},
            {4, 0.3f, 0.25f, disk_, {1.0f, 0.2f, 0.45f}}, {4, 3.4f, 0.25f, disk_, {1.0f, 0.2f, 0.45f}},
        };
        std::vector<float> spokes;
        MeshStyle ns;
        ns.alpha    = 1.0f;
        ns.rim      = 1.6f;
        ns.emissive = 0.5f;
        useMesh(eye);
        for (const Node& n : nodes) {
            const Ring& r    = rings[n.ring];
            const float ang  = n.phase + t_ * n.speed * (0.7f + cpu_);
            const Vec3 local = {std::cos(ang), 0.0f, std::sin(ang)};
            const Vec3 pos   = r.g.transformPoint(local * r.radius);
            const float sz   = 0.045f + 0.075f * n.metric;
            ns.color         = n.color * 0.7f;
            ns.accent        = n.color;
            drawMesh(sphere_, Mat4::translate(pos) * Mat4::scale(sz), ns);
            addLine(spokes, pos * 0.18f, pos, n.color, 0.10f + 0.28f * n.metric);
        }
        drawLines(spokes, 1.0f);
    }

    static Mat4 scaleXYZ(float x, float y, float z) {
        Mat4 r     = Mat4::identity();
        r.at(0, 0) = x;
        r.at(1, 1) = y;
        r.at(2, 2) = z;
        return r;
    }

    // ---- the Constellation scene
    // --------------------------------------------------------------------------------------------
    void drawConstellation(const Frame& f, const Vec3& eye, float pxPerUnit, Vec3 main, Vec3 accent) {
        (void)f;
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE);
        glDepthMask(GL_FALSE);

        usePoints(pxPerUnit, 0.07f, {0.75f, 0.9f, 1.0f}, 0.85f, 1, 6.0f, 28.0f, 52.0f); // distant stars (no swirl)
        drawPoints(stars_);

        // the Northern Cross: stars + connecting lines
        const auto& cyg = cygnusStars();
        std::vector<float> lines;
        const Vec3 lineColor = {0.25f, 0.75f, 1.0f};
        addLine(lines, cyg[0].pos, cyg[1].pos, lineColor, 0.55f); // Deneb - Sadr
        addLine(lines, cyg[1].pos, cyg[2].pos, lineColor, 0.55f); // Sadr - Albireo
        addLine(lines, cyg[3].pos, cyg[1].pos, lineColor, 0.55f); // Gienah - Sadr
        addLine(lines, cyg[1].pos, cyg[4].pos, lineColor, 0.55f); // Sadr - Delta Cygni
        // celestial coordinate rings & crosshairs in the cross plane
        for (int i = 0; i < 96; ++i) {
            const float a0 = 6.2831853f * i / 96.0f, a1 = 6.2831853f * (i + 1) / 96.0f;
            addLine(lines, {std::cos(a0) * 3.4f, 0, std::sin(a0) * 3.4f},
                    {std::cos(a1) * 3.4f, 0, std::sin(a1) * 3.4f}, {0.0f, 0.75f, 0.95f}, 0.22f);
            addLine(lines, {std::cos(a0) * 6.2f, 0, std::sin(a0) * 6.2f},
                    {std::cos(a1) * 6.2f, 0, std::sin(a1) * 6.2f}, {0.55f, 0.45f, 1.0f}, 0.14f);
        }
        addLine(lines, {-6.4f, 0, 0}, {6.4f, 0, 0}, {0.0f, 0.65f, 0.85f}, 0.10f);
        addLine(lines, {0, 0, -6.4f}, {0, 0, 6.4f}, {0.0f, 0.65f, 0.85f}, 0.10f);
        // user graph
        for (const auto& e : graphEdges_) {
            if (e.a < 0 || e.b < 0 || e.a >= static_cast<int>(graphNodes_.size()) ||
                e.b >= static_cast<int>(graphNodes_.size()))
                continue;
            const auto& A = graphNodes_[static_cast<size_t>(e.a)];
            const auto& B = graphNodes_[static_cast<size_t>(e.b)];
            addLine(lines, A.pos, B.pos, {(A.r + B.r) * 0.5f, (A.g + B.g) * 0.5f, (A.b + B.b) * 0.5f}, 0.38f);
        }
        drawLines(lines, 1.0f);

        for (size_t i = 0; i < cyg.size(); ++i) {
            const float tw = 1.0f + 0.12f * std::sin(t_ * 1.7f + static_cast<float>(i));
            sprite(cyg[i].pos, cyg[i].size * 3.0f * tw, {0.7f, 0.92f, 1.0f}, 0.95f, pxPerUnit, 4.5f);
            sprite(cyg[i].pos, cyg[i].size * 7.5f, main, 0.20f, pxPerUnit, 2.2f);
        }
        for (const auto& n : graphNodes_) {
            const Vec3 c      = n.alert ? Vec3{1.0f, 0.2f, 0.45f} : Vec3{n.r, n.g, n.b};
            const float pulse = n.alert ? 1.0f + 0.25f * std::sin(t_ * 5.0f) : 1.0f;
            sprite(n.pos, n.size * 2.0f * pulse, c, 0.95f, pxPerUnit, 4.0f);
            sprite(n.pos, n.size * 5.0f, c, 0.14f, pxPerUnit, 2.2f);
        }
        sprite({0, 0, 0}, 0.9f, accent, 0.10f, pxPerUnit, 2.0f);
        flushSprites(pxPerUnit);
        (void)eye;
    }

    // ---- camera
    // ---------------------------------------------------------------------------------------------------------------------
    struct Camera {
        float yaw = 0.6f, pitch = 0.28f, dist = 7.6f;
        float yawT = 0.6f, pitchT = 0.28f, distT = 7.6f;
        float minDist = 3.4f, maxDist = 13.0f, idle = 99.0f;
    };
    static Camera defaultCamera(Scene s) {
        Camera c;
        if (s == Scene::Constellation) {
            c.yaw = c.yawT = -0.35f;
            c.pitch = c.pitchT = 0.12f;
            c.dist = c.distT = 11.5f;
            c.minDist        = 4.0f;
            c.maxDist        = 30.0f;
        }
        return c;
    }
    Camera& cam(Scene s) { return s == Scene::Core ? coreCam_ : starCam_; }

    // ---- state
    // -------------------------------------------------------------------------------------------------------------------------
    bool ready_ = false;
    std::string error_;
    Prog meshProg_, pointProg_, lineProg_, bgProg_;
    Mesh sphere_, torus_;
    Points dust_, stars_;
    unsigned dummyVao_ = 0, lineVao_ = 0, lineVbo_ = 0, spriteVaoId_ = 0, spriteVbo_ = 0;
    Camera coreCam_ = defaultCamera(Scene::Core), starCam_ = defaultCamera(Scene::Constellation);
    Mat4 vp_ = Mat4::identity();
    Rect lastView_;
    float lastScale_ = 1.0f;
    int lastFbH_     = 720;
    float t_ = 0, spin_ = 0, audio_ = 0, cpu_ = 0, ram_ = 0, disk_ = 0;
    std::vector<GraphNode> graphNodes_;
    std::vector<GraphEdge> graphEdges_;
    std::vector<float> spriteBatch_;
    std::vector<SpriteStyle> pendingSprites_;
};

} // namespace swan::gfx
