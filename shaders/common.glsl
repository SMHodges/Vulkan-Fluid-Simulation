// shared constants, bindings, uniforms, SDFs, and utilities

// fine 3D MAC grid (divisible by 4 and 8 for 3-level MG and 4x4x4 sort bins)
const int NX0 = 192;
const int NY0 = 112;
const int NZ0 = 112;
const int CELLS0 = NX0 * NY0 * NZ0; // 2,408,448

// MG level 1 (half resolution per axis)
const int NX1 = 96;
const int NY1 = 56;
const int NZ1 = 56;
const int CELLS1 = NX1 * NY1 * NZ1; // 301,056

// MG level 2 (quarter resolution per axis)
const int NX2 = 48;
const int NY2 = 28;
const int NZ2 = 28;
const int CELLS2 = NX2 * NY2 * NZ2; // 37,632

const int MG_OFF0 = 0;
const int MG_OFF1 = CELLS0;
const int MG_OFF2 = CELLS0 + CELLS1;
const int TOTAL_MG = CELLS0 + CELLS1 + CELLS2; // 2,747,136

// spatial sort macro-bins (4x4x4 fine cells per bin)
const int BX = 48;
const int BY = 28;
const int BZ = 28;
const int NUM_BINS = BX * BY * BZ; // 37,632
const int NUM_BINS_PAD = 37888;    // 148 * 256
const int SORT_BLOCKS = 148;

// uniform block matching SimUBO in src/sim_types.h (std140)
struct SimUBO {
    mat4 viewProj;

    vec4 camPos;       // xyz = eye, w = focal length in pixels
    vec4 camForward;   // xyz = forward, w = near plane
    vec4 camRight;     // xyz = right, w = vertical fov (rad)
    vec4 camUp;        // xyz = up, w = aspect ratio

    vec4 simParams;    // x = dt, y = time, z = gravity, w = sound speed
    vec4 phaseParams;  // x = rho water, y = rho air, z = water particle mass, w = air particle mass
    vec4 solverParams; // x = flip water, y = flip air, z = volume corr k, w = EOS blend
    vec4 vortParams;   // x = vort water, y = vort air, z = acoustic damp, w = max speed

    vec4 nozzlePos;    // xyz = grid pos, w = radius
    vec4 nozzleDir;    // xyz = unit dir, w = strength (+blast / -vacuum)
    vec4 nozzlePos2;   // xyz = secondary nozzle pos, w = radius
    vec4 nozzleDir2;   // xyz = secondary nozzle dir, w = strength

    uvec4 counts;      // x = total particles, y = water particles, z = width, w = height
    uvec4 flags;       // x = scenario, y = viz mode, z = frame index, w = src ping-pong (0 = A, 1 = B)

    vec4 timingsA;     // x = FPS, y = frame ms, z = P2G ms, w = MG-SOR ms
    vec4 timingsB;     // x = G2P ms, y = sort ms, z = render ms, w = forces ms
    vec4 hudStats;     // x = max press kPa, y = min press kPa, z = mean div, w = max speed
    vec4 renderParams; // x = air gain, y = slice Z (0..1), z = reserved, w = show HUD
};

layout(push_constant) uniform PushData {
    uint p0;
    uint p1;
    uint p2;
    uint p3;
    float f0;
    float f1;
    float f2;
    float f3;
} pc;

// particle ping-pong buffers
layout(std430, set = 0, binding = 0) buffer PosA { vec4 posA[]; };
layout(std430, set = 0, binding = 1) buffer VelA { vec4 velA[]; };
layout(std430, set = 0, binding = 2) buffer PosB { vec4 posB[]; };
layout(std430, set = 0, binding = 3) buffer VelB { vec4 velB[]; };

// spatial counting sort scratch
layout(std430, set = 0, binding = 4) buffer SortBins {
    uint binCounts[NUM_BINS_PAD];
    uint binOffsets[NUM_BINS_PAD];
    uint binCursors[NUM_BINS_PAD];
    uint blockSums[256];
};

// level 0 fine MAC grid
layout(std430, set = 0, binding = 5)  buffer GridMassW   { float gMassW[]; };
layout(std430, set = 0, binding = 6)  buffer GridMassA   { float gMassA[]; };
layout(std430, set = 0, binding = 7)  buffer GridMomX    { float gMomX[]; };
layout(std430, set = 0, binding = 8)  buffer GridMomY    { float gMomY[]; };
layout(std430, set = 0, binding = 9)  buffer GridMomZ    { float gMomZ[]; };
layout(std430, set = 0, binding = 10) buffer GridVelX    { float gVelX[]; };
layout(std430, set = 0, binding = 11) buffer GridVelY    { float gVelY[]; };
layout(std430, set = 0, binding = 12) buffer GridVelZ    { float gVelZ[]; };
layout(std430, set = 0, binding = 13) buffer GridOldVelX { float gOldVelX[]; };
layout(std430, set = 0, binding = 14) buffer GridOldVelY { float gOldVelY[]; };
layout(std430, set = 0, binding = 15) buffer GridOldVelZ { float gOldVelZ[]; };
layout(std430, set = 0, binding = 16) buffer GridCellVel { vec4  gCellVel[]; };
layout(std430, set = 0, binding = 17) buffer GridVort    { vec4  gVort[]; };
layout(std430, set = 0, binding = 18) buffer GridPressP  { float gPressPrev[]; };

// 3-level MG arrays
layout(std430, set = 0, binding = 19) buffer MgPress    { float mgPress[]; };
layout(std430, set = 0, binding = 20) buffer MgRhs      { float mgRhs[]; };
layout(std430, set = 0, binding = 21) buffer MgInvRhoX  { float mgInvRhoX[]; };
layout(std430, set = 0, binding = 22) buffer MgInvRhoY  { float mgInvRhoY[]; };
layout(std430, set = 0, binding = 23) buffer MgInvRhoZ  { float mgInvRhoZ[]; };
layout(std430, set = 0, binding = 24) buffer MgDiagBeta { float mgDiagBeta[]; };
layout(std430, set = 0, binding = 25) buffer MgSolid    { float mgSolid[]; };

// compute framebuffer buffers
layout(std430, set = 0, binding = 26) buffer RenderDepthA     { uint  rDepthA[]; };
layout(std430, set = 0, binding = 27) buffer RenderDepthB     { uint  rDepthB[]; };
layout(std430, set = 0, binding = 28) buffer RenderWaterThick { float rThick[]; };
layout(std430, set = 0, binding = 29) buffer RenderWaterMeta  { uint  rSurfMeta[]; };
layout(std430, set = 0, binding = 30) buffer RenderThickBlur  { float rThickB[]; };
layout(std430, set = 0, binding = 31) buffer RenderAirFront   { float rAirFront[]; };
layout(std430, set = 0, binding = 32) buffer RenderAirBack    { float rAirBack[]; };

// GPU-reduced diagnostics
layout(std430, set = 0, binding = 33) buffer StatsBuf {
    uint  maxPressBits; // monotonic ordered float bits
    uint  minPressBits; // monotonic ordered float bits
    uint  maxDivBits;
    uint  maxSpeedBits;
    float sumAbsDiv;
    float sumWaterKE;
    float sumAirKE;
    float sumWaterMass;
    float sumAirMass;
    uint  activeWaterCells;
    uint  activeAirCells;
    uint  nanCount;
};

layout(std140, set = 0, binding = 34) uniform UniformBlock {
    SimUBO u;
};

layout(rgba8, set = 0, binding = 35) uniform writeonly image2D outColor;

int cellIdx0(int x, int y, int z) {
    return x + NX0 * (y + NY0 * z);
}

int cellIdx(int x, int y, int z, int nx, int ny) {
    return x + nx * (y + ny * z);
}

ivec3 mgDims(uint level) {
    if (level == 0u) return ivec3(NX0, NY0, NZ0);
    if (level == 1u) return ivec3(NX1, NY1, NZ1);
    return ivec3(NX2, NY2, NZ2);
}

int mgOffset(uint level) {
    if (level == 0u) return MG_OFF0;
    if (level == 1u) return MG_OFF1;
    return MG_OFF2;
}

uint spatialBin(vec3 p) {
    int bx = clamp(int(p.x) >> 2, 0, BX - 1);
    int by = clamp(int(p.y) >> 2, 0, BY - 1);
    int bz = clamp(int(p.z) >> 2, 0, BZ - 1);
    return uint(bx + BX * (by + BY * bz));
}

// signed float to order-preserving uint32 for atomic min/max
uint floatToOrderedUint(float f) {
    uint b = floatBitsToUint(f);
    uint mask = ((b & 0x80000000u) != 0u) ? 0xFFFFFFFFu : 0x80000000u;
    return b ^ mask;
}

uint pcgHash(uint v) {
    uint state = v * 747796405u + 2891336453u;
    uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

float rand01(inout uint seed) {
    seed = pcgHash(seed);
    return float(seed & 0x00FFFFFFu) * (1.0 / 16777216.0);
}

float sdRoundBox(vec3 p, vec3 b, float r) {
    vec3 q = abs(p) - b;
    return length(max(q, 0.0)) + min(max(q.x, max(q.y, q.z)), 0.0) - r;
}

float sdCylinderY(vec3 p, float r, float h) {
    vec2 d = abs(vec2(length(p.xz), p.y)) - vec2(r, h);
    return min(max(d.x, d.y), 0.0) + length(max(d, 0.0));
}

// analytical solid obstacle SDF in grid space (< 0 inside solid)
float obstacleSDF(vec3 p, uint scenario) {
    if (scenario == 0u) {
        // dam break - angled rounded monolith with circular base tunnel
        vec3 c = p - vec3(124.0, 26.0, 56.0);
        const float ca = 0.9702957, sa = 0.2419219; // ~14 deg yaw
        vec3 r = vec3(ca * c.x - sa * c.z, c.y, sa * c.x + ca * c.z);
        float box = sdRoundBox(r, vec3(7.5, 25.0, 20.0), 2.5);
        float tunnel = length(vec2(r.y + 11.0, r.z)) - 9.0;
        float pier = max(box, -tunnel);
        float post = sdCylinderY(p - vec3(92.0, 14.0, 30.0), 6.5, 13.0) - 1.2;
        return min(pier, post);
    } else if (scenario == 1u) {
        // air blowout - three floor nozzle collars
        float r1 = max(sdCylinderY(p - vec3(96.0, 6.0, 56.0), 21.0, 5.5) - 1.0,
                       -(length(p.xz - vec2(96.0, 56.0)) - 13.5));
        float r2 = max(sdCylinderY(p - vec3(52.0, 5.0, 56.0), 13.0, 4.5) - 0.8,
                       -(length(p.xz - vec2(52.0, 56.0)) - 7.8));
        float r3 = max(sdCylinderY(p - vec3(140.0, 5.0, 56.0), 13.0, 4.5) - 0.8,
                       -(length(p.xz - vec2(140.0, 56.0)) - 7.8));
        return min(r1, min(r2, r3));
    } else {
        // twin jet basin - centered floor ridge
        return sdRoundBox(p - vec3(96.0, 8.0, 56.0), vec3(8.0, 7.0, 34.0), 4.0);
    }
}

vec3 obstacleNormal(vec3 p, uint scenario) {
    const float e = 0.35;
    float d0 = obstacleSDF(p, scenario);
    vec3 n = vec3(
        obstacleSDF(p + vec3(e, 0.0, 0.0), scenario) - d0,
        obstacleSDF(p + vec3(0.0, e, 0.0), scenario) - d0,
        obstacleSDF(p + vec3(0.0, 0.0, e), scenario) - d0
    );
    float len = length(n);
    return (len > 1e-5) ? (n / len) : vec3(0.0, 1.0, 0.0);
}

bool isTankWallCell(int x, int y, int z) {
    return (x <= 0 || x >= NX0 - 1 || y <= 0 || y >= NY0 - 1 || z <= 0 || z >= NZ0 - 1);
}

bool isSolidCell0(int x, int y, int z, uint scenario) {
    if (isTankWallCell(x, y, z)) return true;
    return obstacleSDF(vec3(float(x) + 0.5, float(y) + 0.5, float(z) + 0.5), scenario) < 0.0;
}

// map sim pressure to gauge kPa (110-cell tank ~ 2.8m water column ~ 27.5 kPa at g = -42)
float pressToKpa(float pSim) {
    return pSim * (27.5 / 4620.0);
}
