/* Copyright (c) 2026 KSLengYu
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */

/*
 * Read-only dynamic display MUX probe for NVRM.kext (boot-arg nvrmmuxprobe=1|2).
 * Compiled with RM's own command line via rmcc.py (same pattern as nvrm_pmgr.c).
 */

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wsign-conversion"
#pragma clang diagnostic ignored "-Wimplicit-int-conversion"
#pragma clang diagnostic ignored "-Wshorten-64-to-32"
#include <nv.h>
#include <nv-priv.h>
#include <os/os.h>
#include <osapi.h>
#include "gpu/gpu.h"
#include <core/thread_state.h>
#include <core/locks.h>
#include "rmapi/rmapi.h"
#include "ctrl/ctrl2080/ctrl2080internal.h"
#pragma clang diagnostic pop

#include "nvrm_mux_probe.h"

extern NvU32 nv_xnu_mux_probe_level(void);

NV_STATUS nvrm_mux_probe_query(nv_state_t *nv, struct nvrm_mux_probe_info *out);

NV_STATUS nvrm_mux_probe_query(nv_state_t *nv, struct nvrm_mux_probe_info *out)
{
    THREAD_STATE_NODE threadState;
    NV_STATUS st = NV_OK;
    void *fp;
    nvidia_stack_t *sp = NULL;
    OBJGPU *pGpu = nv ? NV_GET_NV_PRIV_PGPU(nv) : NULL;

    if (!out) return NV_ERR_INVALID_ARGUMENT;
    portMemSet(out, 0, sizeof(*out));
    if (nv_xnu_mux_probe_level() == 0) return NV_ERR_NOT_SUPPORTED;
    if (pGpu == NULL) return NV_ERR_INVALID_ARGUMENT;

    NV_ENTER_RM_RUNTIME(sp, fp);
    threadStateInit(&threadState, THREAD_STATE_FLAGS_NONE);
    if ((st = rmapiLockAcquire(API_LOCK_FLAGS_NONE, RM_LOCK_MODULES_OSAPI)) == NV_OK) {
        if ((st = rmDeviceGpuLocksAcquire(pGpu, GPUS_LOCK_FLAGS_NONE, RM_LOCK_MODULES_OSAPI)) == NV_OK) {
            if (!FULL_GPU_SANITY_CHECK(pGpu)) {
                st = NV_ERR_GPU_NOT_FULL_POWER;
            } else {
                NV2080_CTRL_INTERNAL_DISPLAY_GET_STATIC_INFO_PARAMS sinfo;
                RM_API *pRmApi = GPU_GET_PHYSICAL_RMAPI(pGpu);
                NvU32 lrstVal = 0;

                out->bSystemHasMux = pGpu->bSystemHasMux ? 1u : 0u;
                out->acpiValid     = pGpu->acpiMethodData.bValid ? 1u : 0u;
                out->dodStatus     = (uint32_t)pGpu->acpiMethodData.dodMethodData.status;
                out->dodCount      = pGpu->acpiMethodData.dodMethodData.acpiIdListLen / (uint32_t)sizeof(NvU32);
                if (out->dodCount > 0u) {
                    out->dod0 = pGpu->acpiMethodData.dodMethodData.acpiIdList[0];
                }
                out->muxTableLen   = pGpu->acpiMethodData.muxMethodData.tableLen;
                if (out->muxTableLen > 0u) {
                    out->mxdmStatus = (uint32_t)pGpu->acpiMethodData.muxMethodData.acpiIdMuxModeTable[0].status;
                    out->mxdmVal    = pGpu->acpiMethodData.muxMethodData.acpiIdMuxModeTable[0].mode;
                    out->mxidStatus = (uint32_t)pGpu->acpiMethodData.muxMethodData.acpiIdMuxPartTable[0].status;
                    out->mxidVal    = pGpu->acpiMethodData.muxMethodData.acpiIdMuxPartTable[0].mode;
                    out->mxdsStatus = (uint32_t)pGpu->acpiMethodData.muxMethodData.acpiIdMuxStateTable[0].status;
                    out->mxdsVal    = pGpu->acpiMethodData.muxMethodData.acpiIdMuxStateTable[0].mode;
                }

                portMemSet(&sinfo, 0, sizeof(sinfo));
                out->staticInfoStatus = (uint32_t)pRmApi->Control(
                    pRmApi,
                    pGpu->hInternalClient,
                    pGpu->hInternalSubdevice,
                    NV2080_CTRL_CMD_INTERNAL_DISPLAY_GET_STATIC_INFO,
                    &sinfo,
                    sizeof(sinfo));
                if (out->staticInfoStatus == NV_OK) {
                    out->bInternalMuxSupported   = sinfo.bInternalMuxSupported ? 1u : 0u;
                    out->bExternalMuxSupported   = sinfo.bExternalMuxSupported ? 1u : 0u;
                    out->embeddedDisplayPortMask = sinfo.embeddedDisplayPortMask;
                    out->internalDispActiveMask  = sinfo.internalDispActiveMask;
                    out->numHeads                = sinfo.numHeads;
                    out->i2cPort                 = sinfo.i2cPort;
                }

                if (out->dod0 != 0u) {
                    out->lrstStatus = (uint32_t)osCallACPI_LRST(pGpu, out->dod0, &lrstVal);
                    out->lrstVal    = lrstVal;
                } else {
                    out->lrstStatus = (uint32_t)NV_ERR_OBJECT_NOT_FOUND;
                }
            }
            rmDeviceGpuLocksRelease(pGpu, GPUS_LOCK_FLAGS_NONE, NULL);
        }
        rmapiLockRelease();
    }
    out->lockStatus = (uint32_t)st;
    threadStateFree(&threadState, THREAD_STATE_FLAGS_NONE);
    NV_EXIT_RM_RUNTIME(sp, fp);
    return st;
}
