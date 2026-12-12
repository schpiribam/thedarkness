# The Darkness — Nintendo Switch port (research & plan)

Fan project: a native Switch port of **The Darkness** (Xbox 360, 2007) by static
recompilation, in the spirit of [nfsmw-nx](https://github.com/StevensND/nfsmw-nx).

**Status: planning only.** There is no code yet, and there will be no game data
here — ever. You need your own legally obtained disc.

## Why this repo is empty

A static-recompilation port is generated *from your copy of the game*. The
recompiler reads `default.xex` and emits C++; nothing meaningful can exist in a
public repository except the tooling, the platform layer, the renderer, the
configs and the documentation. That is exactly what `nfsmw-nx` ships, and what
this project would ship.

Read [docs/PORT-PLAN.md](docs/PORT-PLAN.md) before doing anything else.

## The short version

| Question | Answer |
|---|---|
| Is there already a recompilation? | Yes — [Estacado](https://github.com/invinceble55-wq/Estacado-The-Darkness-Recomp), PC/Windows, D3D12, v0.9.8 (Oct 2026) |
| Can it be reused for the Switch? | The generated code and game hooks — yes; the D3D12 renderer — no |
| What has to be written | Horizon platform layer + Vulkan bring-up on NVK + tuning |
| Is it realistic? | Technically yes, but it is a multi-month project with a real risk of not reaching 30 FPS |
| Can it be built on this PC? | No. See [docs/PORT-PLAN.md § 7](docs/PORT-PLAN.md#7-что-нужно-от-тебя) |

## Layout (proposed)

```
app/        Switch program: Horizon layer, hooks, input, audio, video
sdk/        ReXGlue SDK + Horizon platform backend
shaders/    XenosRecomp -> SPIR-V shader library tools
config/     recompilation configs for The Darkness (no game data)
docs/       plan, architecture, risks
tools/      build and packaging scripts
```

## Legal

Unofficial, non-commercial fan project, not affiliated with Starbreeze, 2K or
Microsoft. No assets or program code from the original game are included or
distributed. Running homebrew on a Switch requires custom firmware, which
violates Nintendo's ToS.
