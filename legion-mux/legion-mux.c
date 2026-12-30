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
#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/graphics/IOGraphicsLib.h>
#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <libproc.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <math.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

#include "mux_proto.h"

#define MUX_LOCK_PATH       "/var/run/legion-mux.lock"
#define MUX_IGPU_BL_PATH    "/var/run/legion-mux-igpu-bl"
#define MUX_NVRM_CACHE_PATH "/tmp/legion-mux-nvrm.cache"
#define MUX_DGPU_LIST_PATH  "/Library/GPUBundles/nvmtl-dgpu.txt"

static long long get_boot_sec(void)
{
    struct timeval bt = {0};
    size_t len = sizeof(bt);
    if (sysctlbyname("kern.boottime", &bt, &len, NULL, 0) != 0)
        return -1;
    return (long long)bt.tv_sec;
}

static bool load_nvrm_mux_cache(char *buf, size_t cap)
{
    if (!buf || cap == 0)
        return false;
    long long boot = get_boot_sec();
    if (boot <= 0)
        return false;
    FILE *f = fopen(MUX_NVRM_CACHE_PATH, "r");
    if (!f)
        return false;
    char l1[64] = {0};
    bool ok = false;
    if (fgets(l1, sizeof(l1), f) != NULL && atoll(l1) == boot) {
        if (fgets(buf, (int)cap, f) != NULL) {
            size_t n = strlen(buf);
            while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
                buf[--n] = '\0';
            ok = (n > 0);
        }
    }
    fclose(f);
    return ok;
}

static void save_nvrm_mux_cache(const char *raw)
{
    if (!raw || !raw[0])
        return;
    long long boot = get_boot_sec();
    if (boot <= 0)
        return;
    const char *tmp = MUX_NVRM_CACHE_PATH ".tmp";
    FILE *f = fopen(tmp, "w");
    if (!f)
        return;
    fprintf(f, "%lld\n%s\n", boot, raw);
    fclose(f);
    chmod(tmp, 0644);
    rename(tmp, MUX_NVRM_CACHE_PATH);
}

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

static void collect_status(struct full_status *fs, bool live_nvrm)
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

    bool have_raw = false;
    if (fs->env.dgpu_rtd3_state == 3u) {
        have_raw = load_nvrm_mux_cache(fs->nvrm_raw, sizeof(fs->nvrm_raw));
    } else if (!live_nvrm && load_nvrm_mux_cache(fs->nvrm_raw, sizeof(fs->nvrm_raw))) {
        have_raw = true;
    } else if (sysctl_get_str("debug.nvrm_mux_state", fs->nvrm_raw, sizeof(fs->nvrm_raw))) {
        have_raw = true;
        save_nvrm_mux_cache(fs->nvrm_raw);
    }

    if (have_raw) {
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
    } else if (fs->env.dgpu_rtd3_state == 3u && sysctl_get_int("debug.nvaccel_headless", &v)) {
        fs->have_nvrm = true;
        fs->env.dgpu_present = 1u;
        fs->nvrm_kms_state = 3u;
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
        fs->env.igpu_brightness_pct = mux_clamp_brightness((v + 5) / 10);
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
    collect_status(&fs, false);
    if (fs.env.dgpu_rtd3_state == 3u) {
        printf("dGPU is in RTD3 D3cold (0W) — skipping live NVRM probe to avoid waking dGPU\n");
        print_status(&fs, false);
        return 0;
    }
    if (fs.have_lh) {
        (void)sysctl_set_str("debug.legionhybrid", "mux status", false);
    }
    if (fs.have_nvrm && fs.nvrm_level > 0) {
        (void)sysctl_set_str("debug.nvrm_mux_ctrl", "probe", false);
    }
    collect_status(&fs, true);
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
    collect_status(&fs, false);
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
        collect_status(&st, true);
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

static int igpu_raw_to_dgpu_level(int raw_1000)
{
    if (raw_1000 < 0) raw_1000 = 0;
    if (raw_1000 > 1000) raw_1000 = 1000;
    double pct = 0.8 + 99.2 * ((double)raw_1000 / 1000.0);
    long long lvl = llround((pct - 5.0) * 65535.0 / 95.0);
    if (lvl < 0) lvl = 0;
    if (lvl > 65535) lvl = 65535;
    return (int)lvl;
}

static int dgpu_level_to_igpu_raw(int level_65535)
{
    if (level_65535 < 0) level_65535 = 0;
    if (level_65535 > 65535) level_65535 = 65535;
    double pct = 5.0 + 95.0 * ((double)level_65535 / 65535.0);
    long long raw = llround((pct - 0.8) * 1000.0 / 99.2);
    if (raw < 50) raw = 50;
    if (raw > 1000) raw = 1000;
    return (int)raw;
}

static io_service_t find_nvrm_backlight_display(void)
{
    io_iterator_t it = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMainPortDefault,
                                     IOServiceMatching("AppleBacklightDisplay"),
                                     &it) != KERN_SUCCESS) {
        return IO_OBJECT_NULL;
    }
    io_service_t matched = IO_OBJECT_NULL;
    for (io_service_t disp; (disp = IOIteratorNext(it)) != IO_OBJECT_NULL; ) {
        io_service_t cur = disp;
        IOObjectRetain(cur);
        bool is_nvrm = false;
        for (int depth = 0; depth < 6; depth++) {
            io_service_t parent = IO_OBJECT_NULL;
            if (IORegistryEntryGetParentEntry(cur, kIOServicePlane, &parent) != KERN_SUCCESS ||
                parent == IO_OBJECT_NULL) {
                break;
            }
            IOObjectRelease(cur);
            cur = parent;
            if (IOObjectConformsTo(cur, "NVRMNVDAFramebuffer")) {
                is_nvrm = true;
                break;
            }
        }
        IOObjectRelease(cur);
        if (is_nvrm) {
            matched = disp;
            break;
        }
        IOObjectRelease(disp);
    }
    IOObjectRelease(it);
    return matched;
}

static bool read_dgpu_brightness_level(int *out_level)
{
    if (!out_level)
        return false;
    io_service_t disp = find_nvrm_backlight_display();
    if (disp != IO_OBJECT_NULL) {
        float br = -1.0f;
        IOReturn kr = IODisplayGetFloatParameter(disp, kNilOptions,
                                                 CFSTR(kIODisplayBrightnessKey), &br);
        IOObjectRelease(disp);
        if (kr == kIOReturnSuccess && br >= 0.0f && br <= 1.0f) {
            *out_level = (int)llround((double)br * 65535.0);
            return true;
        }
    }
    io_registry_entry_t options = IORegistryEntryFromPath(kIOMainPortDefault, "IODeviceTree:/options");
    if (options != IO_OBJECT_NULL) {
        CFTypeRef val = IORegistryEntryCreateCFProperty(options, CFSTR("nullmoth-backlight"),
                                                        kCFAllocatorDefault, 0);
        IOObjectRelease(options);
        if (val) {
            bool ok = false;
            if (CFGetTypeID(val) == CFDataGetTypeID() && CFDataGetLength((CFDataRef)val) == 3) {
                const uint8_t *b = CFDataGetBytePtr((CFDataRef)val);
                if (b && b[0] == 2) {
                    *out_level = (int)b[1] | ((int)b[2] << 8);
                    ok = true;
                }
            }
            CFRelease(val);
            if (ok)
                return true;
        }
    }
    return false;
}

static bool write_nvrm_backlight_nvram(int level)
{
    if (level < 0) level = 0;
    if (level > 65535) level = 65535;
    io_registry_entry_t options = IORegistryEntryFromPath(kIOMainPortDefault, "IODeviceTree:/options");
    if (options == IO_OBJECT_NULL)
        return false;
    uint8_t bytes[3] = { 0x02, (uint8_t)(level & 0xff), (uint8_t)((level >> 8) & 0xff) };
    CFDataRef data = CFDataCreate(kCFAllocatorDefault, bytes, 3);
    if (!data) {
        IOObjectRelease(options);
        return false;
    }
    kern_return_t kr = IORegistryEntrySetCFProperty(options, CFSTR("nullmoth-backlight"), data);
    CFRelease(data);
    IOObjectRelease(options);
    return kr == KERN_SUCCESS;
}

static void ds_set_brightness_if_avail(CGDirectDisplayID disp_id, float val)
{
    if (disp_id == 0)
        return;
    static void *handle = NULL;
    static int tried = 0;
    static int (*ds_set)(CGDirectDisplayID, float) = NULL;
    if (!tried) {
        tried = 1;
        handle = dlopen("/System/Library/PrivateFrameworks/DisplayServices.framework/DisplayServices", RTLD_LAZY);
        if (handle)
            ds_set = (int (*)(CGDirectDisplayID, float))dlsym(handle, "DisplayServicesSetBrightness");
    }
    if (ds_set)
        (void)ds_set(disp_id, val);
}

static void apply_dgpu_brightness(CGDirectDisplayID builtin_id, int level, int timeout_ms)
{
    if (level < 0) level = 0;
    if (level > 65535) level = 65535;
    float f = (float)level / 65535.0f;
    io_service_t disp = IO_OBJECT_NULL;
    int elapsed = 0;
    while (elapsed < timeout_ms) {
        disp = find_nvrm_backlight_display();
        if (disp != IO_OBJECT_NULL)
            break;
        usleep(150000);
        elapsed += 150;
    }
    if (disp == IO_OBJECT_NULL) {
        printf("sync-bl: dGPU AppleBacklightDisplay not found after %d ms (NVRAM pre-seeded to %d/65535)\n",
               timeout_ms, level);
        return;
    }
    ds_set_brightness_if_avail(builtin_id, f);
    (void)IODisplaySetFloatParameter(disp, kNilOptions, CFSTR(kIODisplayBrightnessKey), f);
    usleep(800000);
    float cur = -1.0f;
    if (IODisplayGetFloatParameter(disp, kNilOptions, CFSTR(kIODisplayBrightnessKey), &cur) != kIOReturnSuccess ||
        fabs((double)cur - (double)f) > 0.02) {
        ds_set_brightness_if_avail(builtin_id, f);
        (void)IODisplaySetFloatParameter(disp, kNilOptions, CFSTR(kIODisplayBrightnessKey), f);
    }
    IOObjectRelease(disp);
    double hw_pct = 5.0 + 95.0 * ((double)level / 65535.0);
    printf("sync-bl: dGPU level=%d/65535 (%.4f, target hw ~%.1f%%)\n", level, (double)f, hw_pct);
}

struct saved_builtin_mode {
    CGDirectDisplayID old_id;
    size_t w, h, pw, ph;
    double hz;
    bool valid;
};

static void capture_builtin_mode(struct saved_builtin_mode *out)
{
    memset(out, 0, sizeof(*out));
    CGDirectDisplayID ids[16];
    uint32_t cnt = 0;
    if (CGGetOnlineDisplayList(16, ids, &cnt) != kCGErrorSuccess)
        return;
    for (uint32_t i = 0; i < cnt; i++) {
        if (!CGDisplayIsBuiltin(ids[i]))
            continue;
        CGDisplayModeRef cur = CGDisplayCopyDisplayMode(ids[i]);
        if (!cur)
            continue;
        out->old_id = ids[i];
        out->w = CGDisplayModeGetWidth(cur);
        out->h = CGDisplayModeGetHeight(cur);
        out->pw = CGDisplayModeGetPixelWidth(cur);
        out->ph = CGDisplayModeGetPixelHeight(cur);
        out->hz = CGDisplayModeGetRefreshRate(cur);
        out->valid = (out->w > 0 && out->h > 0);
        CFRelease(cur);
        printf("capture-mode: id=0x%x %zux%zu (px %zux%zu) @ %.2f Hz\n",
               (unsigned)out->old_id, out->w, out->h, out->pw, out->ph, out->hz);
        return;
    }
}

static int cmd_sync_mode_once(int argc, char **argv)
{
    if (argc != 10)
        return 1;
    CGDirectDisplayID old_id = (CGDirectDisplayID)strtoul(argv[0], NULL, 0);
    size_t target_w = (size_t)strtoull(argv[1], NULL, 10);
    size_t target_h = (size_t)strtoull(argv[2], NULL, 10);
    size_t target_pw = (size_t)strtoull(argv[3], NULL, 10);
    size_t target_ph = (size_t)strtoull(argv[4], NULL, 10);
    double target_hz = (double)strtoll(argv[5], NULL, 10) / 1000.0;
    bool allow_same_id = (atoi(argv[6]) != 0);
    bool allow_fallback = (atoi(argv[7]) != 0);
    int id_fd = atoi(argv[8]);
    int dgpu_bl_level = atoi(argv[9]);

    CGDirectDisplayID ids[16];
    uint32_t cnt = 0;
    CGDirectDisplayID new_id = 0;
    if (CGGetOnlineDisplayList(16, ids, &cnt) == kCGErrorSuccess) {
        for (uint32_t i = 0; i < cnt; i++) {
            if (CGDisplayIsBuiltin(ids[i])) {
                new_id = ids[i];
                break;
            }
        }
    }
    if (new_id == 0) {
        if (id_fd > 2)
            close(id_fd);
        return 10;
    }
    if (new_id == old_id && !allow_same_id) {
        if (id_fd > 2)
            close(id_fd);
        return 11;
    }
    if (id_fd > 2) {
        uint32_t v = (uint32_t)new_id;
        (void)write(id_fd, &v, sizeof(v));
        close(id_fd);
    }

    if (dgpu_bl_level >= 0) {
        int lvl = dgpu_bl_level > 65535 ? 65535 : dgpu_bl_level;
        ds_set_brightness_if_avail(new_id, (float)lvl / 65535.0f);
    }
    if (target_w == 0 || target_h == 0)
        return 0;

    CGDisplayModeRef cur = CGDisplayCopyDisplayMode(new_id);
    const void *keys[1] = { kCGDisplayShowDuplicateLowResolutionModes };
    const void *vals[1] = { kCFBooleanTrue };
    CFDictionaryRef opts = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 1,
                                              &kCFTypeDictionaryKeyCallBacks,
                                              &kCFTypeDictionaryValueCallBacks);
    CFArrayRef modes = CGDisplayCopyAllDisplayModes(new_id, opts);
    if (opts)
        CFRelease(opts);
    if (!cur || !modes || CFArrayGetCount(modes) == 0) {
        if (cur)
            CFRelease(cur);
        if (modes)
            CFRelease(modes);
        return 12;
    }

    bool want_hidpi = (target_pw > target_w);
    CFIndex n = CFArrayGetCount(modes);
    int best_tier = 4;
    long best_dist = LONG_MAX;
    double best_hz = -1.0;
    double best_hz_diff = 1e9;
    bool best_hz_ge = false;
    CGDisplayModeRef best_mode = NULL;

    for (CFIndex i = 0; i < n; i++) {
        CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
        if (!m)
            continue;
        size_t w = CGDisplayModeGetWidth(m);
        size_t h = CGDisplayModeGetHeight(m);
        size_t pw = CGDisplayModeGetPixelWidth(m);
        size_t ph = CGDisplayModeGetPixelHeight(m);
        double hz = CGDisplayModeGetRefreshRate(m);
        bool is_hidpi = (pw > w);
        int tier = 4;
        long dist = labs((long)w - (long)target_w) + labs((long)h - (long)target_h);
        if (w == target_w && h == target_h && pw == target_pw && ph == target_ph)
            tier = 1;
        else if (w == target_w && h == target_h && is_hidpi == want_hidpi)
            tier = 2;
        else if (is_hidpi == want_hidpi)
            tier = 3;
        else
            continue;

        bool take = false;
        if (tier < best_tier) {
            take = true;
        } else if (tier == best_tier) {
            if (tier == 1) {
                bool hz_ge = (hz >= target_hz - 1.0);
                double hz_diff = fabs(hz - target_hz);
                if (hz_ge && !best_hz_ge)
                    take = true;
                else if (hz_ge == best_hz_ge) {
                    if (hz_ge ? (hz_diff < best_hz_diff - 0.1) : (hz > best_hz + 0.1))
                        take = true;
                }
            } else if (tier == 2) {
                if (hz > best_hz + 0.1)
                    take = true;
            } else if (tier == 3) {
                if (dist < best_dist || (dist == best_dist && hz > best_hz + 0.1))
                    take = true;
            }
        }
        if (take) {
            best_tier = tier;
            best_dist = dist;
            best_hz = hz;
            best_hz_diff = fabs(hz - target_hz);
            best_hz_ge = (hz >= target_hz - 1.0);
            best_mode = m;
        }
    }

    if (!best_mode) {
        if (!allow_fallback) {
            CFRelease(modes);
            CFRelease(cur);
            return 13;
        }
        printf("sync-mode: id=0x%x no matching mode for %zux%zu (px %zux%zu) among %ld modes\n",
               (unsigned)new_id, target_w, target_h, target_pw, target_ph, (long)n);
        CFRelease(modes);
        CFRelease(cur);
        return 2;
    }
    if (best_tier > 1 && !allow_fallback) {
        CFRelease(modes);
        CFRelease(cur);
        return 13;
    }

    size_t bw = CGDisplayModeGetWidth(best_mode);
    size_t bh = CGDisplayModeGetHeight(best_mode);
    size_t bpw = CGDisplayModeGetPixelWidth(best_mode);
    size_t bph = CGDisplayModeGetPixelHeight(best_mode);
    double bhz = CGDisplayModeGetRefreshRate(best_mode);
    bool already = CGDisplayModeGetWidth(cur) == bw &&
                   CGDisplayModeGetHeight(cur) == bh &&
                   CGDisplayModeGetPixelWidth(cur) == bpw &&
                   CGDisplayModeGetPixelHeight(cur) == bph &&
                   fabs(CGDisplayModeGetRefreshRate(cur) - bhz) < 0.5;
    int rc = 0;
    if (already) {
        printf("sync-mode: id=0x%x already at %zux%zu (px %zux%zu) @ %.2f Hz (tier=%d)\n",
               (unsigned)new_id, bw, bh, bpw, bph, bhz, best_tier);
    } else {
        CGDisplayConfigRef cfg = NULL;
        CGError e1 = CGBeginDisplayConfiguration(&cfg);
        CGError e2 = (e1 == kCGErrorSuccess) ? CGConfigureDisplayWithDisplayMode(cfg, new_id, best_mode, NULL) : e1;
        CGError e3 = (e2 == kCGErrorSuccess) ? CGCompleteDisplayConfiguration(cfg, kCGConfigurePermanently) : e2;
        if (e2 != kCGErrorSuccess && cfg)
            CGCancelDisplayConfiguration(cfg);
        printf("sync-mode: id=0x%x -> %zux%zu (px %zux%zu) @ %.2f Hz (tier=%d, err=%d/%d/%d)\n",
               (unsigned)new_id, bw, bh, bpw, bph, bhz, best_tier, (int)e1, (int)e2, (int)e3);
        rc = (e1 == kCGErrorSuccess && e2 == kCGErrorSuccess && e3 == kCGErrorSuccess) ? 0 : 14;
    }
    CFRelease(modes);
    CFRelease(cur);
    return rc;
}

static int spawn_sync_mode_once(const char *exe,
                                const struct saved_builtin_mode *saved,
                                int allow_same_id,
                                int allow_fallback,
                                int dgpu_bl_level,
                                CGDirectDisplayID *out_id)
{
    fflush(stdout);
    fflush(stderr);
    int pfd[2];
    if (pipe(pfd) != 0)
        return -1;
    (void)fcntl(pfd[0], F_SETFD, FD_CLOEXEC);

    char a_old[32], a_w[32], a_h[32], a_pw[32], a_ph[32], a_hz[32];
    char a_same[8], a_fb[8], a_fd[16], a_bl[16];
    snprintf(a_old, sizeof(a_old), "0x%x", (unsigned)saved->old_id);
    snprintf(a_w, sizeof(a_w), "%zu", saved->valid ? saved->w : 0);
    snprintf(a_h, sizeof(a_h), "%zu", saved->valid ? saved->h : 0);
    snprintf(a_pw, sizeof(a_pw), "%zu", saved->valid ? saved->pw : 0);
    snprintf(a_ph, sizeof(a_ph), "%zu", saved->valid ? saved->ph : 0);
    snprintf(a_hz, sizeof(a_hz), "%lld", saved->valid ? llround(saved->hz * 1000.0) : 0LL);
    snprintf(a_same, sizeof(a_same), "%d", allow_same_id);
    snprintf(a_fb, sizeof(a_fb), "%d", allow_fallback);
    snprintf(a_fd, sizeof(a_fd), "%d", pfd[1]);
    snprintf(a_bl, sizeof(a_bl), "%d", dgpu_bl_level);

    char *argv[] = {
        (char *)exe,
        (char *)"_sync-mode-once",
        a_old, a_w, a_h, a_pw, a_ph, a_hz, a_same, a_fb, a_fd, a_bl,
        NULL
    };
    pid_t pid = -1;
    int sp = posix_spawn(&pid, exe, NULL, NULL, argv, environ);
    close(pfd[1]);
    if (sp != 0) {
        close(pfd[0]);
        return -1;
    }
    uint32_t id = 0;
    ssize_t r = read(pfd[0], &id, sizeof(id));
    close(pfd[0]);
    if (r == (ssize_t)sizeof(id) && id != 0 && out_id)
        *out_id = (CGDirectDisplayID)id;
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void wait_and_restore_builtin_mode(const struct saved_builtin_mode *saved,
                                          CGDirectDisplayID *out_new_id,
                                          int dgpu_bl_level,
                                          int timeout_ms)
{
    if (out_new_id)
        *out_new_id = 0;
    char exe[PATH_MAX];
    uint32_t exe_sz = sizeof(exe);
    if (_NSGetExecutablePath(exe, &exe_sz) != 0)
        snprintf(exe, sizeof(exe), "/usr/local/bin/legion-mux");

    CGDirectDisplayID discovered_id = 0;
    int rc = -1;
    int elapsed = 0;
    for (elapsed = 0; elapsed < timeout_ms; elapsed += 250) {
        int allow_same_id = (elapsed >= 3000) ? 1 : 0;
        int allow_fallback = (elapsed >= 4000) ? 1 : 0;
        rc = spawn_sync_mode_once(exe, saved, allow_same_id, allow_fallback,
                                  dgpu_bl_level, &discovered_id);
        if (rc == 0 || rc == 2)
            break;
        usleep(250000);
    }
    if (rc == 0 && saved->valid) {
        usleep(1200000);
        (void)spawn_sync_mode_once(exe, saved, 1, 1, dgpu_bl_level, &discovered_id);
    } else if (rc != 0) {
        printf("sync-mode: incomplete after %d ms (rc=%d, new_id=0x%x)\n",
               elapsed, rc, (unsigned)discovered_id);
    }
    if (out_new_id)
        *out_new_id = discovered_id;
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
    collect_status(&fs, !dry_run && target == MUX_OWNER_DGPU);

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
    struct saved_builtin_mode saved_mode;
    memset(&saved_mode, 0, sizeof(saved_mode));
    if (!dry_run)
        capture_builtin_mode(&saved_mode);

    if (target == MUX_OWNER_DGPU) {
        bool have_dgpu_bl = false;
        int dgpu_bl = -1;
        if (!dry_run && fs.xifb_parked == 0 && fs.xifb_bl_raw >= 0) {
            if (fs.xifb_bl_raw > 50)
                save_igpu_bl(fs.xifb_bl_raw);
            dgpu_bl = igpu_raw_to_dgpu_level(fs.xifb_bl_raw);
            have_dgpu_bl = true;
            (void)write_nvrm_backlight_nvram(dgpu_bl);
        }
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
        if (!dry_run) {
            CGDirectDisplayID new_disp_id = 0;
            wait_and_restore_builtin_mode(&saved_mode, &new_disp_id, have_dgpu_bl ? dgpu_bl : -1, 6500);
            if (have_dgpu_bl)
                apply_dgpu_brightness(new_disp_id, dgpu_bl, 4000);
        }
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
        int dgpu_bl = -1;
        int target_igpu_bl = -1;
        if (!dry_run && read_dgpu_brightness_level(&dgpu_bl))
            target_igpu_bl = dgpu_level_to_igpu_raw(dgpu_bl);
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
            if (target_igpu_bl >= 50) {
                (void)sysctl_set_int("debug.xeintelfb_brightness", target_igpu_bl, dry_run);
                save_igpu_bl(target_igpu_bl);
                printf("sync-bl: iGPU raw=%d (from dGPU level=%d/65535)\n", target_igpu_bl, dgpu_bl);
            } else if (!sysctl_get_int("debug.xeintelfb_brightness", &cur_bl) || cur_bl <= 50) {
                int fallback = load_igpu_bl();
                (void)sysctl_set_int("debug.xeintelfb_brightness", fallback > 50 ? fallback : 350, dry_run);
            }
        }
        if (fs.have_xeflip_panel_park)
            (void)sysctl_set_int("debug.nvaccel_xeflip_panel_park", 0, dry_run);
        if (fs.xeflip == 0)
            (void)sysctl_set_int("debug.nvaccel_xeflip", 1, dry_run);
        if (!dry_run) {
            CGDirectDisplayID new_disp_id = 0;
            wait_and_restore_builtin_mode(&saved_mode, &new_disp_id, -1, 6500);
        }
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

static void json_print_escaped(const char *s)
{
    putchar('"');
    for (const unsigned char *p = (const unsigned char *)s; p && *p; p++) {
        if (*p == '"')       fputs("\\\"", stdout);
        else if (*p == '\\') fputs("\\\\", stdout);
        else if (*p == '\b') fputs("\\b", stdout);
        else if (*p == '\f') fputs("\\f", stdout);
        else if (*p == '\n') fputs("\\n", stdout);
        else if (*p == '\r') fputs("\\r", stdout);
        else if (*p == '\t') fputs("\\t", stdout);
        else if (*p < 0x20)  printf("\\u%04x", *p);
        else                 putchar(*p);
    }
    putchar('"');
}

static bool ends_with_dot_app(const char *s)
{
    size_t n = strlen(s);
    return n > 4 && strcasecmp(s + n - 4, ".app") == 0;
}

static bool normalize_dgpu_entry(const char *raw, char *out, size_t cap)
{
    if (!raw || !out || cap == 0)
        return false;
    while (*raw == ' ' || *raw == '\t')
        raw++;
    size_t len = strlen(raw);
    while (len > 0 && (raw[len - 1] == ' ' || raw[len - 1] == '\t'))
        len--;
    if (len == 0 || len >= cap || raw[0] == '#')
        return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)raw[i];
        if (c < 0x20)
            return false;
    }
    memcpy(out, raw, len);
    out[len] = '\0';
    while (len > 1 && out[len - 1] == '/') {
        if (len >= 5 && strncasecmp(out + len - 5, ".app/", 5) == 0) {
            out[--len] = '\0';
        } else {
            break;
        }
    }
    return len > 0 && out[0] != '#';
}

static bool dgpu_entries_equal(const char *a, const char *b)
{
    char na[PATH_MAX], nb[PATH_MAX];
    if (!normalize_dgpu_entry(a, na, sizeof(na)) || !normalize_dgpu_entry(b, nb, sizeof(nb)))
        return false;
    if (ends_with_dot_app(na) && ends_with_dot_app(nb))
        return strcasecmp(na, nb) == 0;
    return strcmp(na, nb) == 0;
}

static bool trim_line_entry(const char *line, char *out, size_t cap)
{
    if (!line || !out || cap == 0)
        return false;
    const char *s = line;
    while (*s == ' ' || *s == '\t')
        s++;
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r' || s[len - 1] == ' ' || s[len - 1] == '\t'))
        len--;
    if (len == 0 || s[0] == '#' || len >= cap)
        return false;
    memcpy(out, s, len);
    out[len] = '\0';
    return true;
}

static int cmd_app_list(bool json)
{
    FILE *f = fopen(MUX_DGPU_LIST_PATH, "r");
    if (!f) {
        if (json)
            puts("[]");
        return 0;
    }
    if (json)
        putchar('[');
    char line[PATH_MAX];
    char entry[PATH_MAX];
    bool first = true;
    while (fgets(line, sizeof(line), f)) {
        if (!trim_line_entry(line, entry, sizeof(entry)))
            continue;
        if (json) {
            if (!first) fputs(", ", stdout);
            json_print_escaped(entry);
            first = false;
        } else {
            puts(entry);
        }
    }
    fclose(f);
    if (json)
        puts("]");
    return 0;
}

static int cmd_app_add(const char *raw_entry)
{
    char norm[PATH_MAX];
    if (!normalize_dgpu_entry(raw_entry, norm, sizeof(norm))) {
        fprintf(stderr, "error: invalid entry\n");
        return 2;
    }
    FILE *f = fopen(MUX_DGPU_LIST_PATH, "r");
    char *orig = NULL;
    size_t orig_len = 0;
    if (f) {
        char line[PATH_MAX];
        char entry[PATH_MAX];
        while (fgets(line, sizeof(line), f)) {
            if (trim_line_entry(line, entry, sizeof(entry)) && dgpu_entries_equal(entry, norm)) {
                fclose(f);
                printf("Already present: %s\n", norm);
                return 0;
            }
        }
        rewind(f);
        size_t cap = 4096;
        orig = (char *)malloc(cap);
        if (!orig) {
            fclose(f);
            fprintf(stderr, "error: out of memory\n");
            return 1;
        }
        size_t r;
        while ((r = fread(orig + orig_len, 1, cap - orig_len, f)) > 0) {
            orig_len += r;
            if (orig_len == cap) {
                size_t ncap = cap * 2;
                char *tmp = (char *)realloc(orig, ncap);
                if (!tmp) {
                    free(orig);
                    fclose(f);
                    fprintf(stderr, "error: out of memory\n");
                    return 1;
                }
                orig = tmp;
                cap = ncap;
            }
        }
        fclose(f);
    }

    const char *tmp_path = MUX_DGPU_LIST_PATH ".tmp";
    FILE *out = fopen(tmp_path, "w");
    if (!out) {
        free(orig);
        fprintf(stderr, "error: cannot write %s: %s\n", tmp_path, strerror(errno));
        return 1;
    }
    if (orig && orig_len > 0) {
        fwrite(orig, 1, orig_len, out);
        if (orig[orig_len - 1] != '\n')
            fputc('\n', out);
    } else if (!orig) {
        fputs("# Apps listed here automatically use NVIDIA RTX 5070 (with NVENC) in Hybrid dual-GPU mode.\n"
              "# WindowServer and all other apps default to Intel iGPU.\n"
              "# Override per launch with NVMTL_GPU=nvidia or NVMTL_GPU=intel.\n", out);
    }
    fprintf(out, "%s\n", norm);
    free(orig);
    if (fflush(out) != 0 || fclose(out) != 0) {
        fprintf(stderr, "error: write failed for %s: %s\n", tmp_path, strerror(errno));
        unlink(tmp_path);
        return 1;
    }
    if (chmod(tmp_path, 0644) != 0 || rename(tmp_path, MUX_DGPU_LIST_PATH) != 0) {
        fprintf(stderr, "error: commit failed for %s: %s\n", MUX_DGPU_LIST_PATH, strerror(errno));
        unlink(tmp_path);
        return 1;
    }
    printf("Added: %s\n", norm);
    return 0;
}

static int cmd_app_remove(int count, char **entries)
{
    if (count <= 0) {
        fprintf(stderr, "error: missing entry to remove\n");
        return 2;
    }
    char targets[64][PATH_MAX];
    int nt = 0;
    for (int i = 0; i < count && nt < 64; i++) {
        if (!normalize_dgpu_entry(entries[i], targets[nt], sizeof(targets[nt]))) {
            fprintf(stderr, "error: invalid entry: %s\n", entries[i]);
            return 2;
        }
        nt++;
    }
    FILE *f = fopen(MUX_DGPU_LIST_PATH, "r");
    if (!f) {
        printf("Removed 0 matching entry(s)\n");
        return 0;
    }
    size_t cap = 4096, len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) {
        fclose(f);
        fprintf(stderr, "error: out of memory\n");
        return 1;
    }
    buf[0] = '\0';
    char line[PATH_MAX];
    char entry[PATH_MAX];
    int removed = 0;
    while (fgets(line, sizeof(line), f)) {
        bool drop = false;
        if (trim_line_entry(line, entry, sizeof(entry))) {
            for (int i = 0; i < nt; i++) {
                if (dgpu_entries_equal(entry, targets[i])) {
                    drop = true;
                    break;
                }
            }
        }
        if (drop) {
            removed++;
            continue;
        }
        size_t ll = strlen(line);
        while (len + ll + 1 > cap) {
            size_t ncap = cap * 2;
            char *tmp = (char *)realloc(buf, ncap);
            if (!tmp) {
                free(buf);
                fclose(f);
                fprintf(stderr, "error: out of memory\n");
                return 1;
            }
            buf = tmp;
            cap = ncap;
        }
        memcpy(buf + len, line, ll);
        len += ll;
        buf[len] = '\0';
    }
    fclose(f);

    if (removed > 0) {
        const char *tmp_path = MUX_DGPU_LIST_PATH ".tmp";
        FILE *out = fopen(tmp_path, "w");
        if (!out) {
            free(buf);
            fprintf(stderr, "error: cannot write %s: %s\n", tmp_path, strerror(errno));
            return 1;
        }
        if (len > 0)
            fwrite(buf, 1, len, out);
        if (fflush(out) != 0 || fclose(out) != 0) {
            free(buf);
            fprintf(stderr, "error: write failed for %s: %s\n", tmp_path, strerror(errno));
            unlink(tmp_path);
            return 1;
        }
        if (chmod(tmp_path, 0644) != 0 || rename(tmp_path, MUX_DGPU_LIST_PATH) != 0) {
            free(buf);
            fprintf(stderr, "error: commit failed for %s: %s\n", MUX_DGPU_LIST_PATH, strerror(errno));
            unlink(tmp_path);
            return 1;
        }
    }
    free(buf);
    printf("Removed %d matching entry(s)\n", removed);
    return 0;
}

struct active_client {
    int  pid;
    char name[128];
    char app[PATH_MAX];
    char path[PROC_PIDPATHINFO_MAXSIZE];
};

static void extract_outermost_app(const char *ppath, char *app_out, size_t cap)
{
    app_out[0] = '\0';
    if (!ppath || !ppath[0] || cap == 0)
        return;
    const char *p = ppath;
    while ((p = strcasestr(p, ".app")) != NULL) {
        char next = p[4];
        if (next == '/' || next == '\0') {
            size_t len = (size_t)((p + 4) - ppath);
            if (len < cap) {
                memcpy(app_out, ppath, len);
                app_out[len] = '\0';
            }
            return;
        }
        p += 4;
    }
}

static void record_active_client(io_object_t obj, struct active_client *list, int *count, int max_count)
{
    if (*count >= max_count)
        return;
    CFTypeRef prop = IORegistryEntryCreateCFProperty(obj, CFSTR("IOUserClientCreator"), kCFAllocatorDefault, 0);
    if (!prop)
        return;
    char creator[256] = {0};
    bool ok = (CFGetTypeID(prop) == CFStringGetTypeID()) &&
              CFStringGetCString((CFStringRef)prop, creator, sizeof(creator), kCFStringEncodingUTF8);
    CFRelease(prop);
    if (!ok)
        return;

    int pid = 0;
    if (sscanf(creator, "pid %d,", &pid) != 1 || pid <= 1)
        return;
    for (int i = 0; i < *count; i++) {
        if (list[i].pid == pid)
            return;
    }

    char ppath[PROC_PIDPATHINFO_MAXSIZE] = {0};
    if (proc_pidpath(pid, ppath, sizeof(ppath)) <= 0)
        return;

    char pname[128] = {0};
    if (proc_name(pid, pname, sizeof(pname)) <= 0 || pname[0] == '\0') {
        const char *slash = strrchr(ppath, '/');
        snprintf(pname, sizeof(pname), "%s", slash ? slash + 1 : ppath);
    }
    if (strcmp(pname, "WindowServer") == 0)
        return;

    struct active_client *ac = &list[*count];
    ac->pid = pid;
    snprintf(ac->name, sizeof(ac->name), "%s", pname);
    snprintf(ac->path, sizeof(ac->path), "%s", ppath);
    extract_outermost_app(ppath, ac->app, sizeof(ac->app));
    (*count)++;
}

static int cmd_app_active(bool json)
{
    int rtd3 = -1;
    if (sysctl_get_int("debug.legionhybrid_rtd3_state", &rtd3) && rtd3 == 3) {
        if (json)
            puts("[]");
        else
            puts("dGPU is in D3cold (0W sleep); no active apps.");
        return 0;
    }
    io_service_t nvr = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NVRM"));
    if (nvr != IO_OBJECT_NULL) {
        bool susp = nvrm_pm_is_suspended(nvr);
        IOObjectRelease(nvr);
        if (susp) {
            if (json)
                puts("[]");
            else
                puts("dGPU is suspended; no active apps.");
            return 0;
        }
    }

    struct active_client clients[256];
    int count = 0;
    memset(clients, 0, sizeof(clients));

    io_iterator_t it = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("NVRMUserClient"), &it) == KERN_SUCCESS) {
        for (io_object_t obj; (obj = IOIteratorNext(it)); IOObjectRelease(obj))
            record_active_client(obj, clients, &count, 256);
        IOObjectRelease(it);
    }

    io_service_t nva = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NVAccel"));
    if (nva != IO_OBJECT_NULL) {
        io_iterator_t cit = IO_OBJECT_NULL;
        if (IORegistryEntryGetChildIterator(nva, kIOServicePlane, &cit) == KERN_SUCCESS) {
            for (io_object_t obj; (obj = IOIteratorNext(cit)); IOObjectRelease(obj)) {
                if (IOObjectConformsTo(obj, "IOAccelDevice2"))
                    record_active_client(obj, clients, &count, 256);
            }
            IOObjectRelease(cit);
        }
        IOObjectRelease(nva);
    }

    if (json) {
        putchar('[');
        for (int i = 0; i < count; i++) {
            if (i > 0) fputs(", ", stdout);
            printf("{\"pid\":%d,\"name\":", clients[i].pid);
            json_print_escaped(clients[i].name);
            fputs(",\"app\":", stdout);
            if (clients[i].app[0]) json_print_escaped(clients[i].app);
            else fputs("null", stdout);
            fputs(",\"path\":", stdout);
            json_print_escaped(clients[i].path);
            putchar('}');
        }
        puts("]");
        return 0;
    }

    if (count == 0) {
        puts("No active apps holding RTX 5070.");
        return 0;
    }
    printf("%-7s %-28s %s\n", "PID", "NAME", "APP/PATH");
    for (int i = 0; i < count; i++) {
        printf("%-7d %-28s %s\n", clients[i].pid, clients[i].name,
               clients[i].app[0] ? clients[i].app : clients[i].path);
    }
    return 0;
}

static int cmd_app(int argc, char **argv)
{
    if (argc < 1) {
        fprintf(stderr, "Usage: legion-mux app list [--json] | add <entry> | remove <entry>... | active [--json]\n");
        return 1;
    }
    const char *sub = argv[0];
    if (strcmp(sub, "list") == 0) {
        bool json = false;
        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "--json") == 0) json = true;
            else {
                fprintf(stderr, "unknown flag for app list: %s\n", argv[i]);
                return 1;
            }
        }
        return cmd_app_list(json);
    }
    if (strcmp(sub, "active") == 0) {
        bool json = false;
        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "--json") == 0) json = true;
            else {
                fprintf(stderr, "unknown flag for app active: %s\n", argv[i]);
                return 1;
            }
        }
        return cmd_app_active(json);
    }
    if (strcmp(sub, "add") == 0) {
        if (argc != 2) {
            fprintf(stderr, "Usage: legion-mux app add <entry>\n");
            return 1;
        }
        return cmd_app_add(argv[1]);
    }
    if (strcmp(sub, "remove") == 0) {
        if (argc < 2) {
            fprintf(stderr, "Usage: legion-mux app remove <entry>...\n");
            return 1;
        }
        return cmd_app_remove(argc - 1, argv + 1);
    }
    fprintf(stderr, "unknown app subcommand: %s\n", sub);
    fprintf(stderr, "Usage: legion-mux app list [--json] | add <entry> | remove <entry>... | active [--json]\n");
    return 1;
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
            "  %s status [--json | --short] [--live]\n"
            "  %s probe\n"
            "  %s loopback-igpu [--dry-run]\n"
            "  %s toggle [--path auto|gsp|acpi] [--dry-run] [--no-lrst]\n"
            "  %s to-dgpu [--path auto|gsp|acpi] [--dry-run] [--no-lrst]\n"
            "  %s to-igpu [--path auto|gsp|acpi] [--dry-run] [--no-lrst]\n"
            "  %s app list [--json]\n"
            "  %s app add <entry>\n"
            "  %s app remove <entry>...\n"
            "  %s app active [--json]\n",
            prog, prog, prog, prog, prog, prog, prog, prog, prog, prog);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        usage(argv[0]);
        return 1;
    }
    const char *cmd = argv[1];
    if (strcmp(cmd, "_sync-mode-once") == 0)
        return cmd_sync_mode_once(argc - 2, argv + 2);
    if (strcmp(cmd, "app") == 0)
        return cmd_app(argc - 2, argv + 2);
    bool dry_run = false;
    bool json = false;
    bool short_out = false;
    bool live_flag = false;
    bool use_lrst = true;
    enum mux_path req_path = MUX_PATH_AUTO;

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--dry-run") == 0)      dry_run = true;
        else if (strcmp(argv[i], "--json") == 0)    json = true;
        else if (strcmp(argv[i], "--short") == 0)   short_out = true;
        else if (strcmp(argv[i], "--live") == 0)    live_flag = true;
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
        collect_status(&fs, live_flag);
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
        collect_status(&fs, false);
        if (!dry_run && fs.have_lh) {
            (void)sysctl_set_str("debug.legionhybrid", "mux status", false);
            collect_status(&fs, false);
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
