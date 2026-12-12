// Mid-asm hooks: guest instruction sites that the recompiler hands to the host.
//
// config/darkness.toml lists 21 addresses where XenonRecomp stops emulating and
// instead emits a call to one of these functions. In each case the host call is
// inserted *before* the guest instruction at that address and receives the live
// registers by reference, so it may adjust them; the original instruction then
// still executes.
//
// On Windows these are used for opt-in additions that the 2007 game never had:
// a FOV slider, developer noclip and movement speed, native mouse look, an
// alternative movement model, and a few read-only probes. Every one of them is
// guarded by a setting whose default is the original behaviour.
//
// The Switch port starts with no-op bodies. That is not a shortcut: because the
// hooks only modify registers that the following guest instruction consumes,
// an empty body leaves the register set untouched and the original instruction
// runs exactly as shipped. This file is therefore the faithful baseline, and
// each feature can be enabled later without touching the generated code.
//
// Parameters are unnamed on purpose. They are a stable contract owned by the
// generated `extern` declarations, and naming unused arguments here would only
// invite -Wunused-parameter noise. The comment above each hook documents the
// guest registers that the Windows implementation reads or writes.

#include "ppc_context.h"

// ---------------------------------------------------------------- rendering
// Observed only by the Windows render trace; no guest state is modified.
//   device, flags, color, depth, stencil, left, top, right, bottom
void ObserveEngineClearRegionMidAsmHook(PPCRegister&, PPCRegister&, PPCRegister&,
                                        PPCRegister&, PPCRegister&, PPCRegister&,
                                        PPCRegister&, PPCRegister&, PPCRegister&) {}

// Inserted at the GPU fence wait. The Windows implementation is empty too.
void CompleteGpuFenceMidAsmHook() {}

// Visual tweak for the flicker scale that lands in the next instruction.
//   multiplier
void ApplyLightFlickerReductionMidAsmHook(PPCRegister&) {}

// ---------------------------------------------------------------- field of view
// Canonical player projection. The hook inspects the message and may rewrite
// the FOV copied to the next store.
//   state, viewport, client, message, fov
void ApplyGameplayFovMidAsmHook(PPCRegister&, PPCRegister&, PPCRegister&,
                               PPCRegister&, PPCRegister&) {}

//   state
void InitializeGameplayFovBaselineMidAsmHook(PPCRegister&) {}
//   state, value
void ConfigureGameplayFovBaselineMidAsmHook(PPCRegister&, PPCRegister&) {}
//   destination, source
void CopyGameplayFovBaselineMidAsmHook(PPCRegister&, PPCRegister&) {}
//   component
void ForgetGameplayFovBaselineMidAsmHook(PPCRegister&) {}

// ---------------------------------------------------------------- camera input
// Replaces the right-stick delta with mouse motion when native mouse look is on.
//   client, stack, pitch, yaw
void ApplyNativeMouseLookMidAsmHook(PPCRegister&, PPCRegister&, PPCRegister&,
                                    PPCRegister&) {}

// ---------------------------------------------------------------- developer tools
//   actor, state, flags
void ApplyDeveloperInvincibilityMidAsmHook(PPCRegister&, PPCRegister&, PPCRegister&) {}
//   actor, state, mode
void ApplyDeveloperNoclipMidAsmHook(PPCRegister&, PPCRegister&, PPCRegister&) {}
//   state, mode
void ApplyDeveloperNoclipStateMidAsmHook(PPCRegister&, PPCRegister&) {}
//   descriptor, active
void ApplyDeveloperNoclipCollisionMidAsmHook(PPCRegister&, PPCRegister&) {}
//   actor, state, forward
void ApplyDeveloperForwardSpeedMidAsmHook(PPCRegister&, PPCRegister&, PPCRegister&) {}
//   actor, state, forward, sidestep
void ApplyDeveloperHorizontalSpeedMidAsmHook(PPCRegister&, PPCRegister&,
                                            PPCRegister&, PPCRegister&) {}

// ---------------------------------------------------------------- alternative movement
// An optional replacement for the shipped locomotion model. Skipping these
// leaves the original animation-driven movement untouched.
//   actor, state, stack, mode, command, forward, side, x, y
void ShapeAlternativeMovementWishMidAsmHook(PPCRegister&, PPCRegister&, PPCRegister&,
                                            PPCRegister&, PPCRegister&, PPCRegister&,
                                            PPCRegister&, PPCRegister&, PPCRegister&) {}
//   actor, state, server, stack, grounded, platformX, platformY
void PrepareAlternativeMovementMidAsmHook(PPCRegister&, PPCRegister&, PPCRegister&,
                                          PPCRegister&, PPCRegister&, PPCRegister&,
                                          PPCRegister&) {}
//   actor, state, server, stack, grounded
void ApplyAlternativeMovementMidAsmHook(PPCRegister&, PPCRegister&, PPCRegister&,
                                        PPCRegister&, PPCRegister&) {}
//   actor, state, server, impulse
void ApplyAlternativeJumpMidAsmHook(PPCRegister&, PPCRegister&, PPCRegister&,
                                    PPCRegister&) {}
//   client, actor, state, matrix
void StabilizeAlternativeMovementCameraMidAsmHook(PPCRegister&, PPCRegister&,
                                                  PPCRegister&, PPCRegister&) {}

// ---------------------------------------------------------------- audio probe
// Read-only diagnostics for XMA source identity during streaming.
//   container, index, slice, expectedSlice, bankFile, offset, length, openerOut
void ObserveXmaSourceSliceMidAsmHook(PPCRegister&, PPCRegister&, PPCRegister&,
                                     PPCRegister&, PPCRegister&, PPCRegister&,
                                     PPCRegister&, PPCRegister&) {}
