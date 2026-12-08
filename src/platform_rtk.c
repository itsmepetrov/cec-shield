#define _POSIX_C_SOURCE 200809L

#include "cec_shield.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

static int parse_reg_dump(const char *dump, const char *name, uint32_t *out_addr, uint32_t *out_val)
{
    size_t nlen = strlen(name);
    const char *p = dump;
    while ((p = strstr(p, name)) != NULL) {
        if (p[nlen] == '(') {
            const char *q = p + nlen + 1;
            if (q[0] == '0' && (q[1] == 'x' || q[1] == 'X')) {
                char *end1 = NULL;
                unsigned long addr = strtoul(q, &end1, 16);
                if (end1 && *end1 == ')') {
                    const char *eq = strchr(end1, '=');
                    if (eq) {
                        eq++;
                        while (*eq && isspace((unsigned char)*eq)) eq++;
                        if (eq[0] == '0' && (eq[1] == 'x' || eq[1] == 'X')) {
                            char *end2 = NULL;
                            unsigned long val = strtoul(eq, &end2, 16);
                            if (end2 > eq) {
                                if (out_addr) *out_addr = (uint32_t)addr;
                                if (out_val)  *out_val  = (uint32_t)val;
                                return 0;
                            }
                        }
                    }
                }
            }
        }
        p += nlen;
    }
    return -1;
}

int rtk_discover_platform(rtk_platform_t *out, char *err_buf, size_t err_sz)
{
    memset(out, 0, sizeof(*out));

    struct utsname u;
    if (uname(&u) != 0) {
        snprintf(err_buf, err_sz, "uname failed");
        return -1;
    }
    snprintf(out->kernel, sizeof(out->kernel), "%.63s", u.release);
    snprintf(out->arch, sizeof(out->arch), "%.31s", u.machine);

    if (!strstr(u.machine, "arm") && !strstr(u.machine, "aarch64")) {
        snprintf(err_buf, err_sz, "unsupported arch: %s", u.machine);
        return -1;
    }

    const char *drv_dir = "/sys/bus/platform/drivers/rtk-cec";
    DIR *dp = opendir(drv_dir);
    if (!dp) {
        snprintf(err_buf, err_sz, "rtk-cec driver not present at %s (non-Realtek SoC or not yet loaded)", drv_dir);
        return -1;
    }

    int found = 0;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        const char *name = de->d_name;
        size_t len = strlen(name);
        if (len > 4 && strcmp(name + len - 4, ".cec") == 0) {
            int all_hex = 1;
            for (size_t i = 0; i < len - 4; i++) {
                if (!isxdigit((unsigned char)name[i])) { all_hex = 0; break; }
            }
            if (all_hex) {
                char hex[32];
                size_t hlen = (len - 4 < sizeof(hex) - 1) ? (len - 4) : (sizeof(hex) - 1);
                memcpy(hex, name, hlen);
                hex[hlen] = '\0';
                out->phys_base = (uint32_t)strtoul(hex, NULL, 16);
                snprintf(out->dev_name, sizeof(out->dev_name), "%.63s", name);
                found = 1;
                break;
            }
        }
    }
    closedir(dp);

    if (!found || out->phys_base == 0) {
        snprintf(err_buf, err_sz, "no <hex>.cec device bound under %s", drv_dir);
        return -1;
    }

    const char *dump_path = "/sys/cec/cec_dump_current_setting";
    FILE *fp = fopen(dump_path, "r");
    if (!fp) {
        snprintf(err_buf, err_sz, "missing %s", dump_path);
        return -1;
    }
    char dump[4096];
    size_t got = fread(dump, 1, sizeof(dump) - 1, fp);
    fclose(fp);
    dump[got] = '\0';

    static const struct { const char *name; uint32_t ofs; } regs[] = {
        { "CEC_CR0",   0x00 },
        { "CEC_RTCR0", 0x04 },
        { "CEC_RXCR0", 0x08 },
        { "CEC_TXCR0", 0x0C },
    };

    for (size_t i = 0; i < sizeof(regs) / sizeof(regs[0]); i++) {
        uint32_t addr = 0, val = 0;
        if (parse_reg_dump(dump, regs[i].name, &addr, &val) != 0) {
            snprintf(err_buf, err_sz, "%s not found in %s", regs[i].name, dump_path);
            return -1;
        }
        if ((addr & UINT32_C(0x1FFFFFFF)) != ((out->phys_base + regs[i].ofs) & UINT32_C(0x1FFFFFFF))) {
            snprintf(err_buf, err_sz, "%s addr 0x%x != base+0x%x (0x%x)",
                     regs[i].name, addr, regs[i].ofs, out->phys_base + regs[i].ofs);
            return -1;
        }
        if (i == 0)
            out->cr0_initial = val;
    }

    if (access("/dev/mem", R_OK | W_OK) != 0) {
        snprintf(err_buf, err_sz, "cannot access /dev/mem");
        return -1;
    }
    if (access("/dev/cec0", R_OK | W_OK) != 0) {
        snprintf(err_buf, err_sz, "cannot access /dev/cec0");
        return -1;
    }

    return 0;
}

int rtk_discover_with_retry(rtk_platform_t *out, volatile int *stop_flag, int max_wait_s,
                            char *err_buf, size_t err_sz)
{
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int logged_wait = 0;

    while (!(*stop_flag)) {
        if (rtk_discover_platform(out, err_buf, err_sz) == 0)
            return 0;

        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if ((now.tv_sec - t0.tv_sec) >= max_wait_s)
            return -1;

        if (!logged_wait) {
            shield_log("waiting for rtk-cec hardware (%s)...", err_buf);
            logged_wait = 1;
        }
        for (int i = 0; i < 10 && !(*stop_flag); i++) {
            struct timespec ts = { 0, 100000000 }; /* 100ms */
            nanosleep(&ts, NULL);
        }
    }
    snprintf(err_buf, err_sz, "stopped during hardware discovery");
    return -1;
}
