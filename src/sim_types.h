#pragma once
// shared constants, linear math, camera, and GPU buffer structs matching shaders/common.glsl

#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>

static constexpr uint32_t NX0 = 192, NY0 = 112, NZ0 = 112;
static constexpr uint32_t CELLS0 = NX0 * NY0 * NZ0; // 2,408,448
static constexpr uint32_t NX1 = 96, NY1 = 56, NZ1 = 56;
static constexpr uint32_t CELLS1 = NX1 * NY1 * NZ1; // 301,056
static constexpr uint32_t NX2 = 48, NY2 = 28, NZ2 = 28;
static constexpr uint32_t CELLS2 = NX2 * NY2 * NZ2; // 37,632
static constexpr uint32_t TOTAL_MG = CELLS0 + CELLS1 + CELLS2; // 2,747,136

static constexpr uint32_t NUM_BINS = 48 * 28 * 28; // 37,632 (4x4x4 fine cells per bin)
static constexpr uint32_t NUM_BINS_PAD = 37888;
static constexpr uint32_t SORT_BLOCKS = 148;

static constexpr uint32_t kSsboCount = 34;
static constexpr uint32_t kBindingUbo = 34;
static constexpr uint32_t kBindingOutImg = 35;
static constexpr uint32_t kTotalBindings = 36;
static constexpr uint32_t kQueryCount = 16;
static constexpr uint32_t kMaxFramesInFlight = 2;
static constexpr float kSimDt = 0.0125f;
static constexpr float kPi = 3.14159265f;

struct Vec3 {
    float x, y, z;
    Vec3 operator+(const Vec3& o) const { return {x + o.x, y + o.y, z + o.z}; }
    Vec3 operator-(const Vec3& o) const { return {x - o.x, y - o.y, z - o.z}; }
    Vec3 operator*(float s) const { return {x * s, y * s, z * s}; }
};

struct Vec4 { float x, y, z, w; };
struct UVec4 { uint32_t x, y, z, w; };

// column-major 4x4 matrix matching GLSL std140 mat4
struct Mat4 { float m[16]; };

inline float dot3(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

inline Vec3 cross3(Vec3 a, Vec3 b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

inline Vec3 normalize3(Vec3 a) {
    float l = std::sqrt(dot3(a, a));
    return (l > 1e-6f) ? Vec3{a.x / l, a.y / l, a.z / l} : Vec3{0.0f, 1.0f, 0.0f};
}

inline Mat4 mat4LookAt(Vec3 eye, Vec3 target, Vec3 upRef) {
    Vec3 f = normalize3(target - eye);
    Vec3 r = normalize3(cross3(f, upRef));
    Vec3 u = cross3(r, f);
    Mat4 out{};
    out.m[0] = r.x;  out.m[4] = r.y;  out.m[8]  = r.z;  out.m[12] = -dot3(r, eye);
    out.m[1] = u.x;  out.m[5] = u.y;  out.m[9]  = u.z;  out.m[13] = -dot3(u, eye);
    out.m[2] = -f.x; out.m[6] = -f.y; out.m[10] = -f.z; out.m[14] =  dot3(f, eye);
    out.m[15] = 1.0f;
    return out;
}

inline Mat4 mat4PerspectiveRH(float fovY, float aspect, float zn, float zf) {
    float t = std::tan(fovY * 0.5f);
    Mat4 out{};
    out.m[0]  = 1.0f / (aspect * t);
    out.m[5]  = 1.0f / t;
    out.m[10] = zf / (zn - zf);
    out.m[11] = -1.0f;
    out.m[14] = (zf * zn) / (zn - zf);
    return out;
}

inline Mat4 mat4Mul(const Mat4& a, const Mat4& b) {
    Mat4 r{};
    for (int c = 0; c < 4; ++c) {
        for (int row = 0; row < 4; ++row) {
            r.m[c * 4 + row] = a.m[0 * 4 + row] * b.m[c * 4 + 0]
                             + a.m[1 * 4 + row] * b.m[c * 4 + 1]
                             + a.m[2 * 4 + row] * b.m[c * 4 + 2]
                             + a.m[3 * 4 + row] * b.m[c * 4 + 3];
        }
    }
    return r;
}

struct alignas(16) SimUBO {
    Mat4 viewProj;

    Vec4 camPos;
    Vec4 camForward;
    Vec4 camRight;
    Vec4 camUp;

    Vec4 simParams;
    Vec4 phaseParams;
    Vec4 solverParams;
    Vec4 vortParams;

    Vec4 nozzlePos;
    Vec4 nozzleDir;
    Vec4 nozzlePos2;
    Vec4 nozzleDir2;

    UVec4 counts;
    UVec4 flags;

    Vec4 timingsA;
    Vec4 timingsB;
    Vec4 hudStats;
    Vec4 renderParams;
};

struct PushData {
    uint32_t p0 = 0, p1 = 0, p2 = 0, p3 = 0;
    float f0 = 0.0f, f1 = 0.0f, f2 = 0.0f, f3 = 0.0f;
};

struct StatsData {
    uint32_t maxPressBits;
    uint32_t minPressBits;
    uint32_t maxDivBits;
    uint32_t maxSpeedBits;
    float sumAbsDiv;
    float sumWaterKE;
    float sumAirKE;
    float sumWaterMass;
    float sumAirMass;
    uint32_t activeWaterCells;
    uint32_t activeAirCells;
    uint32_t nanCount;
};

struct Camera {
    Vec3 target = {96.0f, 48.0f, 56.0f};
    float yaw = 0.24f;
    float pitch = 0.21f;
    float dist = 266.0f;
    float fovY = 40.0f * kPi / 180.0f;

    Vec3 eye() const {
        float cp = std::cos(pitch), sp = std::sin(pitch);
        float cy = std::cos(yaw),   sy = std::sin(yaw);
        return {target.x + dist * cp * sy, target.y + dist * sp, target.z + dist * cp * cy};
    }
};

struct PassTimings {
    float totalMs = 0.0f;
    float sortMs = 0.0f;
    float clearMs = 0.0f;
    float p2gMs = 0.0f;
    float forcesMs = 0.0f;
    float mgSorMs = 0.0f;
    float projectMs = 0.0f;
    float g2pMs = 0.0f;
    float statsMs = 0.0f;
    float renderMs = 0.0f;
    float splatWaterMs = 0.0f;
    float splatAirMs = 0.0f;
    float smoothMs = 0.0f;
    float shadeMs = 0.0f;
};

struct AppConfig {
    uint32_t numParticles = 8388608; // 2^23
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t scenario = 0;
    uint32_t vizMode = 0;
    uint32_t vcycles = 2;
    uint32_t sortEvery = 4;
    uint32_t smoothIters = 3;
    bool tiledP2G = true;
    bool autoNozzles = true;
    bool zeroG = false;
    uint32_t benchmarkFrames = 0;
    bool captureMode = false;
    bool showHud = true;
    int32_t burstFrame = -1;
    std::string spvDir = "build/spv";
    std::string outDir = "renders";
};

inline float orderedUintToFloat(uint32_t u) {
    uint32_t mask = ((u & 0x80000000u) != 0u) ? 0x80000000u : 0xFFFFFFFFu;
    uint32_t b = u ^ mask;
    float f;
    std::memcpy(&f, &b, sizeof(f));
    return f;
}

inline float uintToFloat(uint32_t u) {
    float f;
    std::memcpy(&f, &u, sizeof(f));
    return f;
}

inline float pressToKpa(float pSim) {
    return pSim * (27.5f / 4620.0f);
}
