# Vulkan-Fluid-Simulation
Small test for pure Vulkan shader implementation of two-phase FLIP/PIC fluid and compressible air pressure sim with a 3-level multigrid Helmholtz-Poisson solver, ~8.4 million particles.

## Requirements
- Windows 10/11 x64
- Vulkan 1.3 GPU with `VK_EXT_shader_atomic_float` (`shaderBufferFloat32AtomicAdd` required, `shaderSharedFloat32AtomicAdd` used for tiled P2G)
- MSVC C++20 build tools (Visual Studio)
- `glslang`, `glslangValidator`, or `glslc` (via Vulkan SDK, `PATH`, or placed in `tools\glslang\bin\`)

## Build
```powershell
powershell -ExecutionPolicy Bypass -File build.ps1
```

## Run
- `run.bat` - interactive window, 8,388,608 particles (1920x1080)
- `run_16m.bat` - interactive window, 16,777,216 particles
- `build\vulkan_fluid_8m.exe --help` - CLI flags (`--benchmark`, `--capture`, `--particles`, etc.)

## Controls
- Left-drag / WASD / arrows - orbit camera, scroll - zoom
- Right-drag - air cannon
- Shift + right-drag / middle-drag - vacuum vortex
- `B` / `Space` - center pressure burst
- `1` / `2` / `3` - switch scenario
- `V` - cycle view mode
- `[` / `]` - move pressure slice plane
- `-` / `=` - air glow gain
- `G` - toggle zero-g
- `T` - toggle auto-nozzles
- `M` - toggle 1 or 2 multigrid v-cycles
- `P` - pause, `R` - reset, `H` - toggle HUD
- `C` / `F2` - save PNG to `renders\`
- `F11` - fullscreen, `Esc` - quit
