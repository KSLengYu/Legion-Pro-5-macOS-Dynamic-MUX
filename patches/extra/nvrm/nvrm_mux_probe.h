/* Copyright (c) 2026 KSLengYu
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */

#ifndef NVRM_MUX_PROBE_H
#define NVRM_MUX_PROBE_H

#include <stdint.h>

struct nvrm_mux_probe_info {
    uint32_t lockStatus;
    uint32_t bSystemHasMux;
    uint32_t acpiValid;
    uint32_t dodStatus;
    uint32_t dodCount;
    uint32_t dod0;
    uint32_t muxTableLen;
    uint32_t mxdmStatus;
    uint32_t mxdmVal;
    uint32_t mxidStatus;
    uint32_t mxidVal;
    uint32_t mxdsStatus;
    uint32_t mxdsVal;
    uint32_t lrstStatus;
    uint32_t lrstVal;
    uint32_t staticInfoStatus;
    uint32_t bInternalMuxSupported;
    uint32_t bExternalMuxSupported;
    uint32_t embeddedDisplayPortMask;
    uint32_t internalDispActiveMask;
    uint32_t numHeads;
    uint32_t i2cPort;
};

#endif
