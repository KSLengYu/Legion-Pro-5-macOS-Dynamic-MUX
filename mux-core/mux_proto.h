/* Copyright 2026 KSLengYu
 * SPDX-License-Identifier: Apache-2.0 */

/*
 * Shared dynamic display MUX protocol & state machine for Lenovo Legion Pro 5 16IAX10
 * (Arrow Lake-HX iGPU 8086:7D67 + RTX 5070 Laptop 10de:2D58 + Parade PS8371 eDP MUX).
 *
 * Pure C11 header usable from XNU kernel C/C++ and userspace C tools.
 */
#ifndef LEGION_MUX_PROTO_H
#define LEGION_MUX_PROTO_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Verified 16IAX10 hardware / firmware constants (ssdt20.aml + DSDT.aml) */
#define MUX_EDP_ACPI_ID         0x8000A450u
#define MUX_EDP_DPY_ID          0x00000100u
#define MUX_PS8371_PART_ID      0x00010005u
#define MUX_PS8361_PART_ID      0x00010004u
#define MUX_MODE_DYNAMIC        4u
#define MUX_PCH_GPIO_MXDS       0x00160C97u

/* Step completion bits for rollback tracking */
#define MUX_STEP_QUIESCE_FLIP   (1u << 0)
#define MUX_STEP_PARK_IGPU_FB   (1u << 1)
#define MUX_STEP_TEARDOWN_IGPU  (1u << 2)
#define MUX_STEP_PRE_GSP        (1u << 3)
#define MUX_STEP_HW_SWITCH      (1u << 4)
#define MUX_STEP_POST_GSP       (1u << 5)
#define MUX_STEP_BRINGUP_IGPU   (1u << 6)
#define MUX_STEP_UNPARK_IGPU_FB (1u << 7)
#define MUX_STEP_RESTORE_FLIP   (1u << 8)

enum mux_owner {
    MUX_OWNER_UNKNOWN = 0,
    MUX_OWNER_IGPU    = 1,
    MUX_OWNER_DGPU    = 2
};

enum mux_path {
    MUX_PATH_AUTO        = 0,
    MUX_PATH_GSP_NATIVE  = 1,
    MUX_PATH_ACPI_DIRECT = 2
};

enum mux_phase {
    MUX_PHASE_IDLE        = 0,
    MUX_PHASE_VALIDATE    = 1,
    MUX_PHASE_QUIESCE_SRC = 2,
    MUX_PHASE_PRE_SWITCH  = 3,
    MUX_PHASE_HW_SWITCH   = 4,
    MUX_PHASE_POST_SWITCH = 5,
    MUX_PHASE_BRINGUP_DST = 6,
    MUX_PHASE_ROLLBACK    = 7,
    MUX_PHASE_FAULT       = 8
};

enum mux_err {
    MUX_OK                  =  0,
    MUX_ERR_UNARMED         = -1,
    MUX_ERR_NOOP            = -2,
    MUX_ERR_INVALID_TARGET  = -3,
    MUX_ERR_DGPU_OFF        = -4,
    MUX_ERR_DGPU_D3COLD     = -5,
    MUX_ERR_NO_IGPU_SNAPSHOT= -6,
    MUX_ERR_UNSUPPORTED_HW  = -7,
    MUX_ERR_STEP_FAILED     = -8
};

struct mux_env_state {
    uint32_t armed;
    uint32_t current_owner;        /* enum mux_owner */
    uint32_t mxdm;
    uint32_t mxid;
    uint32_t dgpu_present;
    uint32_t dgpu_rtd3_state;      /* 0 = D0 active, 3 = D3cold */
    uint32_t gsp_internal_mux;
    uint32_t gsp_mux_mask;
    uint32_t igpu_s3_snapshot_valid;
    uint32_t igpu_pipe_active;
    int32_t  igpu_brightness_pct;
    int32_t  dgpu_brightness_pct;
};

struct mux_fsm {
    enum mux_phase phase;
    enum mux_owner from_owner;
    enum mux_owner target_owner;
    enum mux_path  resolved_path;
    enum mux_err   last_err;
    uint32_t       rollback_needed;
    uint32_t       steps_done_mask;
};

static inline int32_t mux_clamp_brightness(int32_t pct)
{
    if (pct < 5)   return 5;
    if (pct > 100) return 100;
    return pct;
}

static inline enum mux_path mux_select_path(const struct mux_env_state *st,
                                            enum mux_path requested)
{
    if (!st) return MUX_PATH_AUTO;
    if (requested == MUX_PATH_GSP_NATIVE) {
        return (st->gsp_internal_mux && st->gsp_mux_mask != 0u)
                   ? MUX_PATH_GSP_NATIVE
                   : MUX_PATH_AUTO;
    }
    if (requested == MUX_PATH_ACPI_DIRECT) {
        return (st->mxdm == MUX_MODE_DYNAMIC && st->mxid == MUX_PS8371_PART_ID)
                   ? MUX_PATH_ACPI_DIRECT
                   : MUX_PATH_AUTO;
    }
    /* AUTO: prefer Path A (GSP native) when supported, else Path B (ACPI direct) */
    if (st->gsp_internal_mux && st->gsp_mux_mask != 0u) {
        return MUX_PATH_GSP_NATIVE;
    }
    if (st->mxdm == MUX_MODE_DYNAMIC && st->mxid == MUX_PS8371_PART_ID) {
        return MUX_PATH_ACPI_DIRECT;
    }
    return MUX_PATH_AUTO;
}

static inline enum mux_err mux_validate_switch(const struct mux_env_state *st,
                                               enum mux_owner target,
                                               enum mux_path requested,
                                               enum mux_path *resolved_path)
{
    enum mux_path p;

    if (!st) return MUX_ERR_UNSUPPORTED_HW;
    if (target != MUX_OWNER_IGPU && target != MUX_OWNER_DGPU) {
        return MUX_ERR_INVALID_TARGET;
    }
    if (!st->armed) {
        return MUX_ERR_UNARMED;
    }
    if ((enum mux_owner)st->current_owner == target) {
        return MUX_ERR_NOOP;
    }
    if (!st->dgpu_present) {
        return MUX_ERR_DGPU_OFF;
    }
    if (st->dgpu_rtd3_state != 0u) {
        return MUX_ERR_DGPU_D3COLD;
    }
    if (!st->igpu_s3_snapshot_valid) {
        return MUX_ERR_NO_IGPU_SNAPSHOT;
    }
    p = mux_select_path(st, requested);
    if (p == MUX_PATH_AUTO) {
        return MUX_ERR_UNSUPPORTED_HW;
    }
    if (resolved_path) {
        *resolved_path = p;
    }
    return MUX_OK;
}

static inline void mux_fsm_init(struct mux_fsm *fsm)
{
    if (!fsm) return;
    fsm->phase           = MUX_PHASE_IDLE;
    fsm->from_owner      = MUX_OWNER_UNKNOWN;
    fsm->target_owner    = MUX_OWNER_UNKNOWN;
    fsm->resolved_path   = MUX_PATH_AUTO;
    fsm->last_err        = MUX_OK;
    fsm->rollback_needed = 0u;
    fsm->steps_done_mask = 0u;
}

static inline enum mux_err mux_fsm_begin(struct mux_fsm *fsm,
                                         const struct mux_env_state *st,
                                         enum mux_owner target,
                                         enum mux_path requested)
{
    enum mux_path path = MUX_PATH_AUTO;
    enum mux_err err;

    if (!fsm || !st) return MUX_ERR_UNSUPPORTED_HW;
    mux_fsm_init(fsm);
    fsm->phase = MUX_PHASE_VALIDATE;
    err = mux_validate_switch(st, target, requested, &path);
    if (err != MUX_OK) {
        fsm->last_err = err;
        fsm->phase    = (err == MUX_ERR_NOOP) ? MUX_PHASE_IDLE : MUX_PHASE_FAULT;
        return err;
    }
    fsm->from_owner    = (enum mux_owner)st->current_owner;
    fsm->target_owner  = target;
    fsm->resolved_path = path;
    fsm->phase         = MUX_PHASE_QUIESCE_SRC;
    return MUX_OK;
}

static inline enum mux_err mux_fsm_advance(struct mux_fsm *fsm,
                                           enum mux_phase next_phase,
                                           uint32_t step_bit)
{
    if (!fsm) return MUX_ERR_STEP_FAILED;
    if (fsm->phase == MUX_PHASE_FAULT || fsm->phase == MUX_PHASE_IDLE) {
        return MUX_ERR_STEP_FAILED;
    }
    fsm->steps_done_mask |= step_bit;
    if (next_phase >= MUX_PHASE_HW_SWITCH ||
        (step_bit & (MUX_STEP_PARK_IGPU_FB | MUX_STEP_TEARDOWN_IGPU | MUX_STEP_HW_SWITCH))) {
        fsm->rollback_needed = 1u;
    }
    fsm->phase = next_phase;
    return MUX_OK;
}

static inline void mux_fsm_fail_and_rollback(struct mux_fsm *fsm, enum mux_err err)
{
    if (!fsm) return;
    fsm->last_err = (err == MUX_OK) ? MUX_ERR_STEP_FAILED : err;
    fsm->rollback_needed = (fsm->steps_done_mask != 0u) ? 1u : 0u;
    fsm->phase = fsm->rollback_needed ? MUX_PHASE_ROLLBACK : MUX_PHASE_FAULT;
}

static inline void mux_fsm_complete(struct mux_fsm *fsm, int rollback_finished)
{
    if (!fsm) return;
    if (rollback_finished) {
        fsm->rollback_needed = 0u;
        fsm->phase = MUX_PHASE_FAULT;
    } else {
        fsm->last_err = MUX_OK;
        fsm->rollback_needed = 0u;
        fsm->phase = MUX_PHASE_IDLE;
    }
}

static inline const char *mux_owner_name(enum mux_owner o)
{
    switch (o) {
    case MUX_OWNER_IGPU: return "igpu";
    case MUX_OWNER_DGPU: return "dgpu";
    default:             return "unknown";
    }
}

static inline const char *mux_path_name(enum mux_path p)
{
    switch (p) {
    case MUX_PATH_GSP_NATIVE:  return "gsp";
    case MUX_PATH_ACPI_DIRECT: return "acpi";
    default:                   return "unsupported";
    }
}

static inline const char *mux_phase_name(enum mux_phase ph)
{
    switch (ph) {
    case MUX_PHASE_IDLE:        return "idle";
    case MUX_PHASE_VALIDATE:    return "validate";
    case MUX_PHASE_QUIESCE_SRC: return "quiesce_src";
    case MUX_PHASE_PRE_SWITCH:  return "pre_switch";
    case MUX_PHASE_HW_SWITCH:   return "hw_switch";
    case MUX_PHASE_POST_SWITCH: return "post_switch";
    case MUX_PHASE_BRINGUP_DST: return "bringup_dst";
    case MUX_PHASE_ROLLBACK:    return "rollback";
    case MUX_PHASE_FAULT:       return "fault";
    default:                    return "unknown";
    }
}

static inline const char *mux_err_name(enum mux_err e)
{
    switch (e) {
    case MUX_OK:                   return "ok";
    case MUX_ERR_UNARMED:          return "unarmed";
    case MUX_ERR_NOOP:             return "noop";
    case MUX_ERR_INVALID_TARGET:   return "invalid_target";
    case MUX_ERR_DGPU_OFF:         return "dgpu_off";
    case MUX_ERR_DGPU_D3COLD:      return "dgpu_d3cold";
    case MUX_ERR_NO_IGPU_SNAPSHOT: return "no_igpu_snapshot";
    case MUX_ERR_UNSUPPORTED_HW:   return "unsupported_hw";
    case MUX_ERR_STEP_FAILED:      return "step_failed";
    default:                       return "unknown_err";
    }
}

#ifdef __cplusplus
}
#endif

#endif /* LEGION_MUX_PROTO_H */
