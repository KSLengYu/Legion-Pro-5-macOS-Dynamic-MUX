/* Copyright 2026 KSLengYu
 * SPDX-License-Identifier: Apache-2.0 */

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "mux_proto.h"

static struct mux_env_state base_env(void)
{
    struct mux_env_state s;
    memset(&s, 0, sizeof(s));
    s.armed = 1u;
    s.current_owner = MUX_OWNER_IGPU;
    s.mxdm = MUX_MODE_DYNAMIC;
    s.mxid = MUX_PS8371_PART_ID;
    s.dgpu_present = 1u;
    s.dgpu_rtd3_state = 0u;
    s.gsp_internal_mux = 0u;
    s.gsp_mux_mask = 0u;
    s.igpu_s3_snapshot_valid = 1u;
    s.igpu_pipe_active = 1u;
    s.igpu_brightness_pct = 65;
    s.dgpu_brightness_pct = 65;
    return s;
}

int main(void)
{
    struct mux_env_state s;
    struct mux_fsm f;
    enum mux_path resolved = MUX_PATH_AUTO;

    /* 1. Brightness clamping */
    assert(mux_clamp_brightness(-10) == 5);
    assert(mux_clamp_brightness(0) == 5);
    assert(mux_clamp_brightness(4) == 5);
    assert(mux_clamp_brightness(5) == 5);
    assert(mux_clamp_brightness(73) == 73);
    assert(mux_clamp_brightness(100) == 100);
    assert(mux_clamp_brightness(150) == 100);

    /* 2. Validation error matrix */
    s = base_env();
    assert(mux_validate_switch(&s, MUX_OWNER_UNKNOWN, MUX_PATH_AUTO, &resolved) == MUX_ERR_INVALID_TARGET);

    s = base_env();
    s.armed = 0u;
    assert(mux_validate_switch(&s, MUX_OWNER_DGPU, MUX_PATH_AUTO, &resolved) == MUX_ERR_UNARMED);

    s = base_env();
    assert(mux_validate_switch(&s, MUX_OWNER_IGPU, MUX_PATH_AUTO, &resolved) == MUX_ERR_NOOP);

    s = base_env();
    s.dgpu_present = 0u;
    assert(mux_validate_switch(&s, MUX_OWNER_DGPU, MUX_PATH_AUTO, &resolved) == MUX_ERR_DGPU_OFF);

    s = base_env();
    s.dgpu_rtd3_state = 3u;
    assert(mux_validate_switch(&s, MUX_OWNER_DGPU, MUX_PATH_AUTO, &resolved) == MUX_ERR_DGPU_D3COLD);

    s = base_env();
    s.igpu_s3_snapshot_valid = 0u;
    assert(mux_validate_switch(&s, MUX_OWNER_DGPU, MUX_PATH_AUTO, &resolved) == MUX_ERR_NO_IGPU_SNAPSHOT);

    s = base_env();
    s.mxid = MUX_PS8361_PART_ID;
    assert(mux_validate_switch(&s, MUX_OWNER_DGPU, MUX_PATH_AUTO, &resolved) == MUX_ERR_UNSUPPORTED_HW);

    s = base_env();
    s.mxdm = 2u;
    assert(mux_validate_switch(&s, MUX_OWNER_DGPU, MUX_PATH_ACPI_DIRECT, &resolved) == MUX_ERR_UNSUPPORTED_HW);

    /* 3. Path A vs Path B resolution */
    s = base_env();
    assert(mux_select_path(&s, MUX_PATH_AUTO) == MUX_PATH_ACPI_DIRECT);
    assert(mux_select_path(&s, MUX_PATH_GSP_NATIVE) == MUX_PATH_AUTO);

    s.gsp_internal_mux = 1u;
    s.gsp_mux_mask = 0u;
    assert(mux_select_path(&s, MUX_PATH_AUTO) == MUX_PATH_ACPI_DIRECT);

    s.gsp_mux_mask = MUX_EDP_DPY_ID;
    assert(mux_select_path(&s, MUX_PATH_AUTO) == MUX_PATH_GSP_NATIVE);
    assert(mux_select_path(&s, MUX_PATH_GSP_NATIVE) == MUX_PATH_GSP_NATIVE);
    assert(mux_select_path(&s, MUX_PATH_ACPI_DIRECT) == MUX_PATH_ACPI_DIRECT);

    /* 4. Full i -> d flow (Path B) */
    s = base_env();
    assert(mux_fsm_begin(&f, &s, MUX_OWNER_DGPU, MUX_PATH_AUTO) == MUX_OK);
    assert(f.resolved_path == MUX_PATH_ACPI_DIRECT);
    assert(f.phase == MUX_PHASE_QUIESCE_SRC);
    assert(mux_fsm_advance(&f, MUX_PHASE_PRE_SWITCH, MUX_STEP_QUIESCE_FLIP | MUX_STEP_PARK_IGPU_FB | MUX_STEP_TEARDOWN_IGPU) == MUX_OK);
    assert(f.rollback_needed == 1u);
    assert(mux_fsm_advance(&f, MUX_PHASE_HW_SWITCH, MUX_STEP_PRE_GSP) == MUX_OK);
    assert(mux_fsm_advance(&f, MUX_PHASE_POST_SWITCH, MUX_STEP_HW_SWITCH) == MUX_OK);
    assert(mux_fsm_advance(&f, MUX_PHASE_BRINGUP_DST, MUX_STEP_POST_GSP) == MUX_OK);
    mux_fsm_complete(&f, 0);
    assert(f.phase == MUX_PHASE_IDLE && f.rollback_needed == 0u && f.last_err == MUX_OK);

    /* 5. Full d -> i flow (Path A) */
    s = base_env();
    s.current_owner = MUX_OWNER_DGPU;
    s.gsp_internal_mux = 1u;
    s.gsp_mux_mask = MUX_EDP_DPY_ID;
    assert(mux_fsm_begin(&f, &s, MUX_OWNER_IGPU, MUX_PATH_AUTO) == MUX_OK);
    assert(f.resolved_path == MUX_PATH_GSP_NATIVE);
    assert(mux_fsm_advance(&f, MUX_PHASE_PRE_SWITCH, MUX_STEP_QUIESCE_FLIP) == MUX_OK);
    assert(mux_fsm_advance(&f, MUX_PHASE_HW_SWITCH, MUX_STEP_PRE_GSP) == MUX_OK);
    assert(mux_fsm_advance(&f, MUX_PHASE_POST_SWITCH, MUX_STEP_HW_SWITCH) == MUX_OK);
    assert(mux_fsm_advance(&f, MUX_PHASE_BRINGUP_DST, MUX_STEP_POST_GSP) == MUX_OK);
    assert(mux_fsm_advance(&f, MUX_PHASE_BRINGUP_DST, MUX_STEP_BRINGUP_IGPU | MUX_STEP_UNPARK_IGPU_FB | MUX_STEP_RESTORE_FLIP) == MUX_OK);
    mux_fsm_complete(&f, 0);
    assert(f.phase == MUX_PHASE_IDLE && f.last_err == MUX_OK);

    /* 6. Mid-flight rollback at every phase */
    for (int step = 0; step < 5; step++) {
        s = base_env();
        assert(mux_fsm_begin(&f, &s, MUX_OWNER_DGPU, MUX_PATH_AUTO) == MUX_OK);
        if (step >= 1) assert(mux_fsm_advance(&f, MUX_PHASE_PRE_SWITCH, MUX_STEP_QUIESCE_FLIP) == MUX_OK);
        if (step >= 2) assert(mux_fsm_advance(&f, MUX_PHASE_HW_SWITCH, MUX_STEP_PARK_IGPU_FB) == MUX_OK);
        if (step >= 3) assert(mux_fsm_advance(&f, MUX_PHASE_POST_SWITCH, MUX_STEP_HW_SWITCH) == MUX_OK);
        if (step >= 4) assert(mux_fsm_advance(&f, MUX_PHASE_BRINGUP_DST, MUX_STEP_POST_GSP) == MUX_OK);
        mux_fsm_fail_and_rollback(&f, MUX_ERR_STEP_FAILED);
        if (step == 0) {
            assert(f.phase == MUX_PHASE_FAULT && f.rollback_needed == 0u);
        } else {
            assert(f.phase == MUX_PHASE_ROLLBACK && f.rollback_needed == 1u);
            mux_fsm_complete(&f, 1);
            assert(f.phase == MUX_PHASE_FAULT && f.rollback_needed == 0u);
        }
        assert(mux_fsm_advance(&f, MUX_PHASE_HW_SWITCH, MUX_STEP_HW_SWITCH) == MUX_ERR_STEP_FAILED);
    }

    /* 7. Name helpers non-null */
    assert(strcmp(mux_owner_name(MUX_OWNER_IGPU), "igpu") == 0);
    assert(strcmp(mux_path_name(MUX_PATH_ACPI_DIRECT), "acpi") == 0);
    assert(strcmp(mux_phase_name(MUX_PHASE_ROLLBACK), "rollback") == 0);
    assert(strcmp(mux_err_name(MUX_ERR_DGPU_D3COLD), "dgpu_d3cold") == 0);

    printf("test_mux_fsm: ALL PASSED\n");
    return 0;
}
