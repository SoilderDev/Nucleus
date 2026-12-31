#ifndef _FPU_H
#define _FPU_H

#include <nucleus/kernel.h>

// The registers of the FPU, SSE and AVX as XSAVE stores them: what FXSAVE does, a header, and
// the upper halves of the AVX registers. The buffers have to be aligned to 64.
#define FXSAVE_SIZE    512
#define FPU_STATE_SIZE 832
// In what FXSAVE leaves to software: which parts there are
#define XSTATE_FEATURES_OFFSET 464
#define FPU_ALIGNED    __attribute__((aligned(64)))

void fpu_init_cpu(void);

void fpu_init_state(u8* state);
// Into a buffer that fpu_init_state() has cleared once
void fpu_save(u8* state);
void fpu_restore(const u8* state);

// Checks what a program has supplied. Without extended, only the part of FXSAVE is there.
bool fpu_state_fix(u8* state, bool extended);

// After changes to the registers of the FPU, which may have been in their initial state
void fpu_state_use_legacy(u8* state);

// What this CPU has: bytes, and the bits of XCR0
usize fpu_state_size(void);
u64 fpu_features(void);

// In uc_flags of a signal's frame: there is more than FXSAVE_SIZE
#define UC_FP_XSTATE 1

// For the frames of signals. "before" is the size of what the frame has in front of it.
usize fpu_frame_size(void);
bool fpu_to_user(u64 address, u8* state, usize before);
bool fpu_from_user(u8* state, u64 address);

#endif
