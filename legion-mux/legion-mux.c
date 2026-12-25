/* Copyright 2026 KSLengYu
 * SPDX-License-Identifier: Apache-2.0 */

/*
 * legion-mux — Userspace dynamic display MUX coordinator for Lenovo Legion Pro 5 16IAX10.
 * Uses the shared state machine and validation invariants from mux_proto.h.
 *
 * Subcommands:
 *   status [--json]
 *   probe
 *   loopback-igpu [--dry-run]
 *   to-dgpu [--path auto|gsp|acpi] [--dry-run] [--no-lrst]
 *   to-igpu [--path auto|gsp|acpi] [--dry-run] [--no-lrst]
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <mach/mach.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include "mux_proto.h"

#define MUX_LOCK_PATH     "/var/run/legion-mux.lock"
#define MUX_IGPU_BL_PATH  "/var/run/legion-mux-igpu-bl"

static int acquire_mux_lock(void)
{
    int fd = open(MUX_LOCK_PATH, O_CREAT | O_RDWR, 0644);
    if (fd < 0) {
        fprintf(stderr, "ABORT: cannot open %s: %s\n", MUX_LOCK_PATH, strerror(errno));
        return -1;
    }
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        if (errno == EWOULDBLOCK)
            fprintf(stderr, "ABORT: another legion-mux switch is in progress\n");
        else
            fprintf(stderr, "ABORT: flock %s failed: %s\n", MUX_LOCK_PATH, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

static void release_mux_lock(int fd)
{
    if (fd >= 0) {
        (void)flock(fd, LOCK_UN);
        close(fd);
    }
}

static void save_igpu_bl(int raw)
{
    if (raw <= 50 || raw > 1000)
        return;
    FILE *f = fopen(MUX_IGPU_BL_PATH, "w");
    if (!f)
        return;
    fprintf(f, "%d\n", raw);
    fclose(f);
}

static int load_igpu_bl(void)
{
    FILE *f = fopen(MUX_IGPU_BL_PATH, "r");
    if (!f)
        return -1;
    int val = -1;
    if (fscanf(f, "%d", &val) != 1 || val <= 50 || val > 1000)
        val = -1;
    fclose(f);
    return val;
}

static bool sysctl_get_int(const char *name, int *out)
{
    size_t len = sizeof(*out);
    if (sysctlbyname(name, out, &len, NULL, 0) != 0)
        return false;
    return len == sizeof(*out);
}

static bool sysctl_get_str(const char *name, char *buf, size_t cap)
{
    if (!buf || cap == 0)
        return false;
    size_t len = cap - 1;
    if (sysctlbyname(name, buf, &len, NULL, 0) != 0) {
        buf[0] = '\0';
        return false;
    }
    if (len >= cap)
        len = cap - 1;
    buf[len] = '\0';
    return true;
}

static int sysctl_set_int(const char *name, int val, bool dry_run)
{
    if (dry_run) {
        printf("[dry-run] sysctl -w %s=%d\n", name, val);
        return 0;
    }
    if (sysctlbyname(name, NULL, NULL, &val, sizeof(val)) != 0) {
        fprintf(stderr, "error: sysctl -w %s=%d failed: %s\n", name, val, strerror(errno));
        return -1;
    }
    return 0;
}

static int sysctl_set_str(const char *name, const char *val, bool dry_run)
{
    if (dry_run) {
        printf("[dry-run] sysctl -w %s=\"%s\"\n", name, val);
        return 0;
    }
    if (sysctlbyname(name, NULL, NULL, (void *)val, strlen(val) + 1) != 0) {
        fprintf(stderr, "error: sysctl -w %s=\"%s\" failed: %s\n", name, val, strerror(errno));
        return -1;
    }
    return 0;
}

static bool parse_u32_field(const char *s, const char *key, uint32_t *out)
{
    const char *p = strstr(s, key);
    if (!p)
        return false;
    p += strlen(key);
    char *end = NULL;
    unsigned long v = strtoul(p, &end, 0);
    if (end == p)
        return false;
    *out = (uint32_t)v;
    return true;
}

struct full_status {
    struct mux_env_state env;
    bool have_lh;
    bool have_nvrm;
    bool have_nvrmfb;
    bool have_nvrmfb_mux_blank;
    bool have_xegfx;
    bool have_xifb;
    bool have_xeflip_panel_park;
    int  lh_armed;
    int  nvrm_armed;
    int  nvrm_level;
    int  nvrm_has_mux;
    int  nvrm_ext_mux;
    uint32_t nvrm_edp_mask;
    uint32_t nvrm_lrst;
    uint32_t nvrm_kms_state;
    int  xg_mux_mask;
    int  xifb_parked;
    int  xeflip;
    int  xeflip_panel_park;
    int  iop_flip;
    int  nv_connected;
    int  xifb_bl_raw;
    char nvrm_raw[320];
};

static void collect_status(struct full_status *fs)
{
    int v = 0;
    memset(fs, 0, sizeof(*fs));
    fs->env.igpu_brightness_pct = 50;
    fs->env.dgpu_brightness_pct = 50;
    fs->nv_connected = -1;
    fs->xeflip = -1;
    fs->iop_flip = -1;
    fs->xifb_bl_raw = -1;

    if (sysctl_get_int("debug.legionhybrid_armed", &v)) {
        fs->have_lh = true;
        fs->lh_armed = v;
    }
    if (sysctl_get_int("debug.legionhybrid_rtd3_state", &v)) {
        fs->env.dgpu_rtd3_state = (uint32_t)v;
    }
    if (sysctl_get_int("debug.legionhybrid_mux_state", &v)) {
        if (v == MUX_OWNER_IGPU || v == MUX_OWNER_DGPU)
            fs->env.current_owner = (uint32_t)v;
    }

    if (sysctl_get_str("debug.nvrm_mux_state", fs->nvrm_raw, sizeof(fs->nvrm_raw))) {
        uint32_t tmp = 0;
        fs->have_nvrm = true;
        fs->env.dgpu_present = 1u;
        if (parse_u32_field(fs->nvrm_raw, "level=", &tmp))    fs->nvrm_level = (int)tmp;
        if (parse_u32_field(fs->nvrm_raw, "armed=", &tmp))    fs->nvrm_armed = (int)tmp;
        if (parse_u32_field(fs->nvrm_raw, "hasMux=", &tmp))   fs->nvrm_has_mux = (int)tmp;
        if (parse_u32_field(fs->nvrm_raw, "intMux=", &tmp))   fs->env.gsp_internal_mux = tmp;
        if (parse_u32_field(fs->nvrm_raw, "extMux=", &tmp))   fs->nvrm_ext_mux = (int)tmp;
        if (parse_u32_field(fs->nvrm_raw, "kmsState=", &tmp)) fs->nvrm_kms_state = tmp;
        if (parse_u32_field(fs->nvrm_raw, "eDPMask=", &tmp)) {
            fs->nvrm_edp_mask = tmp;
            if (fs->env.gsp_internal_mux && (fs->nvrm_kms_state == 1u || fs->nvrm_kms_state == 2u))
                fs->env.gsp_mux_mask = tmp;
        }
        if (parse_u32_field(fs->nvrm_raw, "mxdm=", &tmp))     fs->env.mxdm = tmp;
        if (parse_u32_field(fs->nvrm_raw, "mxid=", &tmp))     fs->env.mxid = tmp;
        if (parse_u32_field(fs->nvrm_raw, "mxds=", &tmp)) {
            if ((!fs->have_lh || fs->env.current_owner == MUX_OWNER_UNKNOWN) &&
                (tmp == MUX_OWNER_IGPU || tmp == MUX_OWNER_DGPU))
                fs->env.current_owner = tmp;
        }
        if (parse_u32_field(fs->nvrm_raw, "lrst=", &tmp))     fs->nvrm_lrst = tmp;
    }

    if (sysctl_get_int("debug.nvrmfb_hotplug", &v)) {
        fs->have_nvrmfb = true;
    }
    if (sysctl_get_int("debug.nvrmfb_mux_blank", &v)) {
        fs->have_nvrmfb_mux_blank = true;
    }
    if (sysctl_get_int("debug.nvaccel_xeflip", &v)) {
        fs->xeflip = v;
    }
    if (sysctl_get_int("debug.nvaccel_xeflip_panel_park", &v)) {
        fs->have_xeflip_panel_park = true;
        fs->xeflip_panel_park = v;
    }
    if (sysctl_get_int("debug.nvaccel_iop_flip", &v)) {
        fs->iop_flip = v;
    }
    if (sysctl_get_int("debug.xegfx_mux_status", &v)) {
        fs->have_xegfx = true;
        fs->xg_mux_mask = v;
        fs->env.igpu_s3_snapshot_valid = (v & 0x01) ? 1u : 0u;
        fs->env.igpu_pipe_active = (v & 0x02) ? 1u : 0u;
    }
    if (sysctl_get_int("debug.xeintelfb_mux_park", &v)) {
        fs->have_xifb = true;
        fs->xifb_parked = v;
    }
    if (sysctl_get_int("debug.xeintelfb_brightness", &v)) {
        fs->xifb_bl_raw = v;
        fs->env.igpu_brightness_pct = mux_clamp_brightness((v * 100) / 1024);
    }

    fs->env.armed = (fs->lh_armed && fs->nvrm_armed && fs->have_xegfx && fs->have_xifb) ? 1u : 0u;
}

static void print_status(const struct full_status *fs, bool json)
{
    enum mux_path auto_path = mux_select_path(&fs->env, MUX_PATH_AUTO);
    if (json) {
        printf("{\n"
               "  \"owner\": \"%s\",\n"
               "  \"resolved_path\": \"%s\",\n"
               "  \"armed\": %u,\n"
               "  \"mxdm\": \"0x%x\",\n"
               "  \"mxid\": \"0x%x\",\n"
               "  \"lrst\": \"0x%x\",\n"
               "  \"dgpu_present\": %u,\n"
               "  \"dgpu_rtd3_state\": %u,\n"
               "  \"gsp_internal_mux\": %u,\n"
               "  \"gsp_ext_mux\": %d,\n"
               "  \"gsp_edp_mask\": \"0x%x\",\n"
               "  \"kms_state\": %u,\n"
               "  \"igpu_mux_mask\": \"0x%x\",\n"
               "  \"igpu_s3_snapshot_valid\": %u,\n"
               "  \"igpu_pipe_active\": %u,\n"
               "  \"igpu_fb_parked\": %d,\n"
               "  \"igpu_brightness_pct\": %d,\n"
               "  \"xeflip\": %d,\n"
               "  \"iop_flip\": %d,\n"
               "  \"kexts\": { \"legionhybrid\": %s, \"nvrm\": %s, \"nvrmfb\": %s, \"xegfx\": %s, \"xegfxintelfb\": %s }\n"
               "}\n",
               mux_owner_name((enum mux_owner)fs->env.current_owner),
               mux_path_name(auto_path),
               fs->env.armed,
               fs->env.mxdm, fs->env.mxid, fs->nvrm_lrst,
               fs->env.dgpu_present, fs->env.dgpu_rtd3_state,
               fs->env.gsp_internal_mux, fs->nvrm_ext_mux, fs->nvrm_edp_mask,
               fs->nvrm_kms_state,
               (unsigned)fs->xg_mux_mask,
               fs->env.igpu_s3_snapshot_valid,
               fs->env.igpu_pipe_active,
               fs->xifb_parked,
               fs->env.igpu_brightness_pct,
               fs->xeflip, fs->iop_flip,
               fs->have_lh ? "true" : "false",
               fs->have_nvrm ? "true" : "false",
               fs->have_nvrmfb ? "true" : "false",
               fs->have_xegfx ? "true" : "false",
               fs->have_xifb ? "true" : "false");
        return;
    }
    printf("=== Legion 16IAX10 Dynamic MUX Status ===\n");
    printf("Owner / Path     : %s / %s (armed=%u)\n",
           mux_owner_name((enum mux_owner)fs->env.current_owner),
           mux_path_name(auto_path), fs->env.armed);
    printf("Kexts present    : LH=%d(arm=%d) NVRM=%d(arm=%d,lvl=%d) NVRMFB=%d XeGfx=%d XeGfxIntelFB=%d\n",
           fs->have_lh, fs->lh_armed, fs->have_nvrm, fs->nvrm_armed, fs->nvrm_level,
           fs->have_nvrmfb, fs->have_xegfx, fs->have_xifb);
    printf("ACPI / EC        : MXDM=0x%x MXID=0x%x LRST=0x%x\n",
           fs->env.mxdm, fs->env.mxid, fs->nvrm_lrst);
    printf("dGPU / GSP-RM    : present=%u RTD3=D%u hasMux=%d intMux=%u extMux=%d eDPMask=0x%x kmsState=%u\n",
           fs->env.dgpu_present, fs->env.dgpu_rtd3_state, fs->nvrm_has_mux,
           fs->env.gsp_internal_mux, fs->nvrm_ext_mux, fs->nvrm_edp_mask, fs->nvrm_kms_state);
    printf("iGPU / Display14 : mask=0x%x s3_valid=%u pipe_active=%u parked=%d bl=%d%% (raw=%d)\n",
           (unsigned)fs->xg_mux_mask, fs->env.igpu_s3_snapshot_valid,
           fs->env.igpu_pipe_active, fs->xifb_parked, fs->env.igpu_brightness_pct, fs->xifb_bl_raw);
    printf("Compositor flags : xeflip=%d iop_flip=%d\n", fs->xeflip, fs->iop_flip);
}

static int cmd_probe(void)
{
    struct full_status fs;
    collect_status(&fs);
    if (fs.have_lh) {
        (void)sysctl_set_str("debug.legionhybrid", "mux status", false);
    }
    if (fs.have_nvrm && fs.nvrm_level > 0) {
        (void)sysctl_set_str("debug.nvrm_mux_ctrl", "probe", false);
    }
    collect_status(&fs);
    print_status(&fs, false);
    enum mux_path p = mux_select_path(&fs.env, MUX_PATH_AUTO);
    if (p == MUX_PATH_GSP_NATIVE) {
        printf("Verdict: PATH A (GSP_NATIVE) supported!\n");
    } else if (p == MUX_PATH_ACPI_DIRECT) {
        printf("Verdict: PATH B (ACPI_DIRECT via PS8371 + PCH GPIO 0x00160C97) supported!\n");
    } else {
        printf("Verdict: NOT READY / UNSUPPORTED (check kexts, boot-args, and MXDM/MXID)\n");
        return 2;
    }
    return 0;
}

static int cmd_loopback(bool dry_run)
{
    int lock_fd = -1;
    if (!dry_run) {
        lock_fd = acquire_mux_lock();
        if (lock_fd < 0)
            return 2;
    }
    int rc_out = 0;
    struct full_status fs;
    collect_status(&fs);
    if (!dry_run && (!fs.have_xegfx || !fs.have_xifb)) {
        fprintf(stderr, "error: XeGfx / XeGfxIntelFB MUX sysctls missing\n");
        rc_out = 2;
        goto lb_out;
    }
    if (!dry_run && !fs.env.igpu_s3_snapshot_valid) {
        fprintf(stderr, "error: Display 14 S3 snapshot is not valid (mask=0x%x)\n", (unsigned)fs.xg_mux_mask);
        rc_out = 3;
        goto lb_out;
    }
    bool use_panel_park = fs.have_xeflip_panel_park;
    bool restore_xeflip = (!use_panel_park && fs.xeflip == 1);
    if (use_panel_park)
        (void)sysctl_set_int("debug.nvaccel_xeflip_panel_park", 1, dry_run);
    else if (restore_xeflip)
        (void)sysctl_set_int("debug.nvaccel_xeflip", 0, dry_run);
    if (sysctl_set_int("debug.xeintelfb_mux_park", 1, dry_run) != 0) {
        if (use_panel_park) (void)sysctl_set_int("debug.nvaccel_xeflip_panel_park", 0, dry_run);
        else if (restore_xeflip) (void)sysctl_set_int("debug.nvaccel_xeflip", 1, dry_run);
        rc_out = 4;
        goto lb_out;
    }
    if (sysctl_set_int("debug.xegfx_mux_op", 1, dry_run) != 0) {
        (void)sysctl_set_int("debug.xeintelfb_mux_park", 0, dry_run);
        if (use_panel_park) (void)sysctl_set_int("debug.nvaccel_xeflip_panel_park", 0, dry_run);
        else if (restore_xeflip) (void)sysctl_set_int("debug.nvaccel_xeflip", 1, dry_run);
        rc_out = 5;
        goto lb_out;
    }
    if (dry_run)
        printf("[dry-run] sleep 1\n");
    else
        sleep(1);
    int rc = sysctl_set_int("debug.xegfx_mux_op", 2, dry_run);
    (void)sysctl_set_int("debug.xeintelfb_mux_park", 0, dry_run);
    if (use_panel_park)
        (void)sysctl_set_int("debug.nvaccel_xeflip_panel_park", 0, dry_run);
    else if (restore_xeflip)
        (void)sysctl_set_int("debug.nvaccel_xeflip", 1, dry_run);
    printf("loopback-igpu: %s\n", rc == 0 ? "PASS" : "FAIL");
    rc_out = rc == 0 ? 0 : 6;
lb_out:
    release_mux_lock(lock_fd);
    return rc_out;
}

static bool wait_for_nv_owner(bool dry_run, int timeout_ms)
{
    if (dry_run) {
        printf("[dry-run] wait up to %d ms for MXDS==2 / NVRM connect\n", timeout_ms);
        return true;
    }
    int elapsed = 0;
    while (elapsed < timeout_ms) {
        struct full_status st;
        (void)sysctl_set_str("debug.legionhybrid", "mux status", false);
        collect_status(&st);
        if (st.env.current_owner == MUX_OWNER_DGPU || st.nvrm_kms_state == 2u)
            return true;
        usleep(100000);
        elapsed += 100;
    }
    return false;
}

static void rollback_to_igpu(enum mux_path path, bool dry_run, int saved_bl_raw, bool have_panel_park, bool restore_xeflip)
{
    fprintf(stderr, "ROLLBACK: restoring internal panel to iGPU...\n");
    if (path == MUX_PATH_GSP_NATIVE) {
        (void)sysctl_set_str("debug.nvrm_mux_ctrl", "gsp_switch_i", dry_run);
        (void)sysctl_set_int("debug.nvrmfb_hotplug", 1, dry_run);
    } else {
        (void)sysctl_set_str("debug.nvrm_mux_ctrl", "dpy_longpulse_off", dry_run);
        (void)sysctl_set_int("debug.nvrmfb_hotplug", 1, dry_run);
        if (!dry_run) usleep(200000);
        (void)sysctl_set_str("debug.legionhybrid", "mux lrst 1", dry_run);
        (void)sysctl_set_str("debug.legionhybrid", "mux igpu", dry_run);
        (void)sysctl_set_str("debug.legionhybrid", "mux lrst 2", dry_run);
        (void)sysctl_set_int("debug.nvrmfb_hotplug", 1, dry_run);
    }
    if (!dry_run) usleep(100000);
    (void)sysctl_set_int("debug.xegfx_mux_op", 2, dry_run);
    (void)sysctl_set_int("debug.xeintelfb_mux_park", 0, dry_run);
    if (!dry_run) {
        int cur_bl = -1;
        usleep(200000);
        if (saved_bl_raw > 50) {
            (void)sysctl_set_int("debug.xeintelfb_brightness", saved_bl_raw, dry_run);
        } else if (!sysctl_get_int("debug.xeintelfb_brightness", &cur_bl) || cur_bl <= 50) {
            int fallback = load_igpu_bl();
            (void)sysctl_set_int("debug.xeintelfb_brightness", fallback > 50 ? fallback : 350, dry_run);
        }
    } else if (saved_bl_raw > 50) {
        (void)sysctl_set_int("debug.xeintelfb_brightness", saved_bl_raw, dry_run);
    }
    if (have_panel_park)
        (void)sysctl_set_int("debug.nvaccel_xeflip_panel_park", 0, dry_run);
    if (restore_xeflip)
        (void)sysctl_set_int("debug.nvaccel_xeflip", 1, dry_run);
}

static void rollback_to_dgpu(enum mux_path path, bool dry_run, bool have_nvrmfb_mux_blank)
{
    fprintf(stderr, "ROLLBACK: restoring internal panel to dGPU...\n");
    if (path == MUX_PATH_GSP_NATIVE) {
        (void)sysctl_set_str("debug.nvrm_mux_ctrl", "gsp_switch_d", dry_run);
        (void)sysctl_set_int("debug.nvrmfb_hotplug", 1, dry_run);
    } else {
        (void)sysctl_set_str("debug.legionhybrid", "mux lrst 1", dry_run);
        (void)sysctl_set_str("debug.legionhybrid", "mux dgpu", dry_run);
        (void)sysctl_set_str("debug.legionhybrid", "mux lrst 2", dry_run);
        if (!dry_run) usleep(300000);
        (void)sysctl_set_str("debug.nvrm_mux_ctrl", "dpy_longpulse_on", dry_run);
        if (!dry_run) usleep(500000);
        (void)sysctl_set_int("debug.nvrmfb_hotplug", 1, dry_run);
    }
    if (have_nvrmfb_mux_blank)
        (void)sysctl_set_int("debug.nvrmfb_mux_blank", 0, dry_run);
}

static bool nvrm_pm_is_suspended(io_service_t nvr)
{
    if (nvr == IO_OBJECT_NULL)
        return false;
    CFTypeRef prop = IORegistryEntryCreateCFProperty(nvr, CFSTR("nvrm-pm"), kCFAllocatorDefault, 0);
    if (!prop)
        return false;
    bool susp = false;
    if (CFGetTypeID(prop) == CFStringGetTypeID()) {
        char buf[64] = {0};
        if (CFStringGetCString((CFStringRef)prop, buf, sizeof(buf), kCFStringEncodingUTF8))
            susp = (strcmp(buf, "suspended") == 0);
    }
    CFRelease(prop);
    return susp;
}

static bool acquire_dgpu_rtd3_hold(io_connect_t *out_conn, int timeout_ms)
{
    if (out_conn)
        *out_conn = IO_OBJECT_NULL;
    io_connect_t conn = IO_OBJECT_NULL;
    io_service_t nvr = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NVRM"));
    if (nvr != IO_OBJECT_NULL) {
        kern_return_t kr = IOServiceOpen(nvr, mach_task_self(), 0, &conn);
        if (kr != KERN_SUCCESS)
            conn = IO_OBJECT_NULL;
    }
    if (conn == IO_OBJECT_NULL) {
        io_service_t nva = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NVAccel"));
        if (nva != IO_OBJECT_NULL) {
            kern_return_t kr = IOServiceOpen(nva, mach_task_self(), 1, &conn);
            IOObjectRelease(nva);
            if (kr != KERN_SUCCESS)
                conn = IO_OBJECT_NULL;
        }
    }
    if (out_conn)
        *out_conn = conn;

    int rtd3 = 0;
    bool have_rtd3 = sysctl_get_int("debug.legionhybrid_rtd3_state", &rtd3);
    bool susp = nvrm_pm_is_suspended(nvr);
    if ((!have_rtd3 || rtd3 == 0) && !susp) {
        if (nvr != IO_OBJECT_NULL)
            IOObjectRelease(nvr);
        return true;
    }

    int elapsed = 0;
    while (elapsed < timeout_ms) {
        usleep(50000);
        elapsed += 50;
        have_rtd3 = sysctl_get_int("debug.legionhybrid_rtd3_state", &rtd3);
        susp = nvrm_pm_is_suspended(nvr);
        if ((!have_rtd3 || rtd3 == 0) && !susp) {
            usleep(300000);
            printf("rtd3-wake: dGPU + NVKMS resumed to running in %d ms\n", elapsed);
            if (nvr != IO_OBJECT_NULL)
                IOObjectRelease(nvr);
            return true;
        }
    }
    if (nvr != IO_OBJECT_NULL)
        IOObjectRelease(nvr);
    return false;
}

static int cmd_switch(enum mux_owner target, enum mux_path req_path, bool dry_run, bool use_lrst)
{
    struct full_status fs;
    struct mux_fsm fsm;
    io_connect_t rtd3_hold = IO_OBJECT_NULL;
    int lock_fd = -1;
    int rc = 0;

    if (!dry_run) {
        lock_fd = acquire_mux_lock();
        if (lock_fd < 0)
            return 2;
    }

    if (!dry_run && target == MUX_OWNER_DGPU) {
        if (!acquire_dgpu_rtd3_hold(&rtd3_hold, 10000)) {
            fprintf(stderr, "ABORT [dgpu]: RTD3 D3cold -> D0 wake timed out\n");
            rc = 2;
            goto out;
        }
    }
    collect_status(&fs);

    if (dry_run) {
        /* Synthesize a valid armed environment when dry-running offline so the full sequence prints clearly. */
        if (!fs.have_nvrm) {
            fs.env.armed = 1u;
            fs.env.current_owner = (target == MUX_OWNER_DGPU) ? MUX_OWNER_IGPU : MUX_OWNER_DGPU;
            fs.env.mxdm = MUX_MODE_DYNAMIC;
            fs.env.mxid = MUX_PS8371_PART_ID;
            fs.env.dgpu_present = 1u;
            fs.env.dgpu_rtd3_state = 0u;
            fs.env.igpu_s3_snapshot_valid = 1u;
        }
    }

    if (req_path == MUX_PATH_GSP_NATIVE && fs.env.gsp_internal_mux && fs.nvrm_edp_mask != 0)
        fs.env.gsp_mux_mask = fs.nvrm_edp_mask;

    enum mux_err err = mux_fsm_begin(&fsm, &fs.env, target, req_path);
    if (err != MUX_OK) {
        fprintf(stderr, "ABORT [%s]: %s (phase=%s)\n",
                mux_owner_name(target), mux_err_name(err), mux_phase_name(fsm.phase));
        rc = (err == MUX_ERR_NOOP) ? 0 : 2;
        goto out;
    }
    printf("mux switch: %s -> %s via path=%s (dry_run=%d, lrst=%d, bl=%d%%)\n",
           mux_owner_name(fsm.from_owner), mux_owner_name(fsm.target_owner),
           mux_path_name(fsm.resolved_path), (int)dry_run, (int)use_lrst, fs.env.igpu_brightness_pct);

    bool use_panel_park = fs.have_xeflip_panel_park;
    bool restore_xeflip = (!use_panel_park && fs.xeflip == 1);
    int saved_bl_raw = fs.xifb_bl_raw;

    if (target == MUX_OWNER_DGPU) {
        if (!dry_run && fs.xifb_parked == 0 && fs.xifb_bl_raw > 50)
            save_igpu_bl(fs.xifb_bl_raw);
        if (use_panel_park) {
            if (sysctl_set_int("debug.nvaccel_xeflip_panel_park", 1, dry_run) != 0)
                goto fail_i2d;
        } else if (restore_xeflip && sysctl_set_int("debug.nvaccel_xeflip", 0, dry_run) != 0) {
            goto fail_i2d;
        }
        (void)mux_fsm_advance(&fsm, MUX_PHASE_QUIESCE_SRC, MUX_STEP_QUIESCE_FLIP);
        if (sysctl_set_int("debug.xeintelfb_mux_park", 1, dry_run) != 0)
            goto fail_i2d;
        (void)mux_fsm_advance(&fsm, MUX_PHASE_PRE_SWITCH, MUX_STEP_PARK_IGPU_FB);
        if (sysctl_set_int("debug.xegfx_mux_op", 1, dry_run) != 0)
            goto fail_i2d;
        if (!use_panel_park && restore_xeflip)
            (void)sysctl_set_int("debug.nvaccel_xeflip", 1, dry_run);
        (void)mux_fsm_advance(&fsm, MUX_PHASE_HW_SWITCH, MUX_STEP_TEARDOWN_IGPU);

        if (fsm.resolved_path == MUX_PATH_GSP_NATIVE) {
            if (sysctl_set_str("debug.nvrm_mux_ctrl", "gsp_switch_d", dry_run) != 0)
                goto fail_i2d;
            if (fs.have_nvrmfb)
                (void)sysctl_set_int("debug.nvrmfb_hotplug", 1, dry_run);
        } else {
            if (use_lrst && sysctl_set_str("debug.legionhybrid", "mux lrst 1", dry_run) != 0)
                goto fail_i2d;
            if (sysctl_set_str("debug.legionhybrid", "mux dgpu", dry_run) != 0)
                goto fail_i2d;
            if (use_lrst && sysctl_set_str("debug.legionhybrid", "mux lrst 2", dry_run) != 0)
                goto fail_i2d;
            if (dry_run)
                printf("[dry-run] usleep 300000\n");
            else
                usleep(300000);
            if (sysctl_set_str("debug.nvrm_mux_ctrl", "dpy_longpulse_on", dry_run) != 0)
                goto fail_i2d;
            if (dry_run)
                printf("[dry-run] usleep 500000\n");
            else
                usleep(500000);
            if (sysctl_set_int("debug.nvrmfb_hotplug", 1, dry_run) != 0)
                goto fail_i2d;
        }
        (void)mux_fsm_advance(&fsm, MUX_PHASE_BRINGUP_DST, MUX_STEP_HW_SWITCH);

        if (!wait_for_nv_owner(dry_run, 4000))
            goto fail_i2d;
        mux_fsm_complete(&fsm, 0);
        printf("to-dgpu: OK\n");
        rc = 0;
        goto out;

fail_i2d:
        mux_fsm_fail_and_rollback(&fsm, MUX_ERR_STEP_FAILED);
        if (fsm.rollback_needed) {
            rollback_to_igpu(fsm.resolved_path, dry_run, saved_bl_raw, use_panel_park, restore_xeflip);
            mux_fsm_complete(&fsm, 1);
        }
        rc = 5;
        goto out;
    } else {
        (void)mux_fsm_advance(&fsm, MUX_PHASE_HW_SWITCH, MUX_STEP_PRE_GSP);
        if (fs.have_nvrmfb_mux_blank) {
            (void)sysctl_set_int("debug.nvrmfb_mux_blank", 1, dry_run);
            if (dry_run)
                printf("[dry-run] usleep 30000\n");
            else
                usleep(30000);
        }
        if (fsm.resolved_path == MUX_PATH_GSP_NATIVE) {
            if (sysctl_set_str("debug.nvrm_mux_ctrl", "gsp_switch_i", dry_run) != 0)
                goto fail_d2i;
            if (fs.have_nvrmfb)
                (void)sysctl_set_int("debug.nvrmfb_hotplug", 1, dry_run);
        } else {
            (void)sysctl_set_str("debug.nvrm_mux_ctrl", "dpy_longpulse_off", dry_run);
            if (fs.have_nvrmfb)
                (void)sysctl_set_int("debug.nvrmfb_hotplug", 1, dry_run);
            if (dry_run)
                printf("[dry-run] usleep 200000\n");
            else
                usleep(200000);
            if (use_lrst && sysctl_set_str("debug.legionhybrid", "mux lrst 1", dry_run) != 0)
                goto fail_d2i;
            if (sysctl_set_str("debug.legionhybrid", "mux igpu", dry_run) != 0)
                goto fail_d2i;
            if (sysctl_set_int("debug.nvrmfb_hotplug", 1, dry_run) != 0)
                goto fail_d2i;
            if (use_lrst && sysctl_set_str("debug.legionhybrid", "mux lrst 2", dry_run) != 0)
                goto fail_d2i;
        }
        (void)mux_fsm_advance(&fsm, MUX_PHASE_BRINGUP_DST, MUX_STEP_HW_SWITCH);
        if (dry_run)
            printf("[dry-run] usleep 100000\n");
        else
            usleep(100000);
        if (sysctl_set_int("debug.xegfx_mux_op", 2, dry_run) != 0)
            goto fail_d2i;
        (void)mux_fsm_advance(&fsm, MUX_PHASE_BRINGUP_DST, MUX_STEP_BRINGUP_IGPU);
        if (sysctl_set_int("debug.xeintelfb_mux_park", 0, dry_run) != 0)
            goto fail_d2i;
        (void)mux_fsm_advance(&fsm, MUX_PHASE_BRINGUP_DST, MUX_STEP_UNPARK_IGPU_FB);
        if (!dry_run) {
            int cur_bl = -1;
            usleep(200000);
            if (!sysctl_get_int("debug.xeintelfb_brightness", &cur_bl) || cur_bl <= 50) {
                int fallback = load_igpu_bl();
                (void)sysctl_set_int("debug.xeintelfb_brightness", fallback > 50 ? fallback : 350, dry_run);
            }
        }
        if (fs.have_xeflip_panel_park)
            (void)sysctl_set_int("debug.nvaccel_xeflip_panel_park", 0, dry_run);
        if (fs.xeflip == 0)
            (void)sysctl_set_int("debug.nvaccel_xeflip", 1, dry_run);
        mux_fsm_complete(&fsm, 0);
        printf("to-igpu: OK\n");
        rc = 0;
        goto out;

fail_d2i:
        mux_fsm_fail_and_rollback(&fsm, MUX_ERR_STEP_FAILED);
        if (fsm.rollback_needed) {
            rollback_to_dgpu(fsm.resolved_path, dry_run, fs.have_nvrmfb_mux_blank);
            mux_fsm_complete(&fsm, 1);
        }
        rc = 6;
        goto out;
    }

out:
    if (rtd3_hold != IO_OBJECT_NULL) {
        IOServiceClose(rtd3_hold);
        rtd3_hold = IO_OBJECT_NULL;
    }
    release_mux_lock(lock_fd);
    return rc;
}

static enum mux_path parse_path(const char *s)
{
    if (strcmp(s, "gsp") == 0)  return MUX_PATH_GSP_NATIVE;
    if (strcmp(s, "acpi") == 0) return MUX_PATH_ACPI_DIRECT;
    return MUX_PATH_AUTO;
}

static void usage(const char *prog)
{
    fprintf(stderr,
            "Usage:\n"
            "  %s status [--json | --short]\n"
            "  %s probe\n"
            "  %s loopback-igpu [--dry-run]\n"
            "  %s toggle [--path auto|gsp|acpi] [--dry-run] [--no-lrst]\n"
            "  %s to-dgpu [--path auto|gsp|acpi] [--dry-run] [--no-lrst]\n"
            "  %s to-igpu [--path auto|gsp|acpi] [--dry-run] [--no-lrst]\n",
            prog, prog, prog, prog, prog, prog);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        usage(argv[0]);
        return 1;
    }
    const char *cmd = argv[1];
    bool dry_run = false;
    bool json = false;
    bool short_out = false;
    bool use_lrst = true;
    enum mux_path req_path = MUX_PATH_AUTO;

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--dry-run") == 0)      dry_run = true;
        else if (strcmp(argv[i], "--json") == 0)    json = true;
        else if (strcmp(argv[i], "--short") == 0)   short_out = true;
        else if (strcmp(argv[i], "--no-lrst") == 0) use_lrst = false;
        else if (strcmp(argv[i], "--path") == 0 && i + 1 < argc) {
            req_path = parse_path(argv[++i]);
        } else {
            fprintf(stderr, "unknown flag: %s\n", argv[i]);
            usage(argv[0]);
            return 1;
        }
    }

    if (strcmp(cmd, "status") == 0) {
        struct full_status fs;
        collect_status(&fs);
        if (short_out) {
            printf("%s (rtd3=D%u)\n",
                   mux_owner_name((enum mux_owner)fs.env.current_owner),
                   fs.env.dgpu_rtd3_state);
        } else {
            print_status(&fs, json);
        }
        return 0;
    }
    if (strcmp(cmd, "probe") == 0)         return cmd_probe();
    if (strcmp(cmd, "loopback-igpu") == 0) return cmd_loopback(dry_run);
    if (strcmp(cmd, "toggle") == 0) {
        struct full_status fs;
        collect_status(&fs);
        if (!dry_run && fs.have_lh) {
            (void)sysctl_set_str("debug.legionhybrid", "mux status", false);
            collect_status(&fs);
        }
        if (fs.env.current_owner == MUX_OWNER_IGPU)
            return cmd_switch(MUX_OWNER_DGPU, req_path, dry_run, use_lrst);
        if (fs.env.current_owner == MUX_OWNER_DGPU)
            return cmd_switch(MUX_OWNER_IGPU, req_path, dry_run, use_lrst);
        fprintf(stderr, "ABORT [toggle]: current MUX owner unknown (owner=%s)\n",
                mux_owner_name((enum mux_owner)fs.env.current_owner));
        return 2;
    }
    if (strcmp(cmd, "to-dgpu") == 0)       return cmd_switch(MUX_OWNER_DGPU, req_path, dry_run, use_lrst);
    if (strcmp(cmd, "to-igpu") == 0)       return cmd_switch(MUX_OWNER_IGPU, req_path, dry_run, use_lrst);

    usage(argv[0]);
    return 1;
}
