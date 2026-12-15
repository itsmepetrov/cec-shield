#define _POSIX_C_SOURCE 200809L

#include "cec_shield.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/*
 * Linux V4L2 extended controls ABI for LG webOS Realtek HDMI HPD control (/dev/video12),
 * matching LG's native /usr/sbin/arccontroller EarcConnection::offonHPD(int port).
 */
struct v4l2_ext_control_abi {
    uint32_t id;
    uint32_t size;
    uint32_t reserved2[1];
    union {
        void    *ptr;
        uint64_t value64;
    };
} __attribute__((packed));

struct v4l2_ext_controls_abi {
    uint32_t ctrl_class;
    uint32_t count;
    uint32_t error_idx;
    uint32_t reserved[2];
    struct v4l2_ext_control_abi *controls;
};

struct v4l2_ext_hdmi_hpd_abi {
    uint32_t port;      /* 1..4 (webOS system.arcPort) */
    uint32_t hpd_state; /* 0=disable, 1=enable, 2=restart (off->on) */
};

_Static_assert(sizeof(struct v4l2_ext_control_abi) == 20, "v4l2_ext_control ABI size");
_Static_assert(sizeof(struct v4l2_ext_controls_abi) == (sizeof(void *) == 8 ? 32 : 24),
               "v4l2_ext_controls ABI size");

#define LG_V4L2_HDMI_DEV        "/dev/video12"
#define LG_V4L2_CTRL_CLASS_USER UINT32_C(0x00980000)
#define LG_V4L2_CID_HDMI_HPD    UINT32_C(0x00985909)
#define LG_VIDIOC_S_EXT_CTRLS   (0xC0000000UL | ((unsigned long)sizeof(struct v4l2_ext_controls_abi) << 16) | ((unsigned long)'V' << 8) | 72UL)

static uint64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000ULL + (uint64_t)(t.tv_nsec / 1000000L);
}

static json_val_t *luna_call(const char *uri, const char *payload)
{
    int pfd[2];
    if (pipe(pfd) != 0)
        return NULL;

    char full_uri[160];
    snprintf(full_uri, sizeof(full_uri), "luna://%s", uri);

    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return NULL;
    }
    if (pid == 0) {
        close(pfd[0]);
        dup2(pfd[1], STDOUT_FILENO);
        close(pfd[1]);
        int dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) {
            dup2(dn, STDERR_FILENO);
            if (dn > 2) close(dn);
        }
        char *argv[] = {
            "/usr/bin/luna-send", "-n", "1", "-w", "1500",
            full_uri, (char *)(payload ? payload : "{}"), NULL
        };
        execv(argv[0], argv);
        _exit(127);
    }

    close(pfd[1]);
    int flags = fcntl(pfd[0], F_GETFL, 0);
    if (flags >= 0) fcntl(pfd[0], F_SETFL, flags | O_NONBLOCK);

    char buf[16384];
    size_t len = 0;
    uint64_t dl = now_ms() + 1800ULL;

    while (len + 1 < sizeof(buf)) {
        uint64_t cur = now_ms();
        if (cur >= dl) break;
        int wait_ms = (int)(dl - cur);
        if (wait_ms > 200) wait_ms = 200;

        struct pollfd pf = { pfd[0], POLLIN, 0 };
        int pr = poll(&pf, 1, wait_ms);
        if (pr > 0) {
            ssize_t r = read(pfd[0], buf + len, sizeof(buf) - 1 - len);
            if (r > 0) {
                len += (size_t)r;
            } else if (r == 0) {
                break;
            } else if (errno != EAGAIN && errno != EINTR) {
                break;
            }
        } else if (pr < 0 && errno != EINTR) {
            break;
        }
    }
    close(pfd[0]);

    int st = 0;
    if (waitpid(pid, &st, WNOHANG) == 0) {
        kill(pid, SIGKILL);
        waitpid(pid, &st, 0);
    }

    if (len == 0)
        return NULL;
    buf[len] = '\0';
    return json_parse(buf);
}

static int is_excluded_input(const shield_config_t *cfg, const char *dev_id)
{
    if (!dev_id || !dev_id[0]) return 0;
    for (int i = 0; i < cfg->exclude_input_count; i++) {
        if (strcasecmp(dev_id, cfg->exclude_inputs[i]) == 0)
            return 1;
    }
    return 0;
}

static int is_excluded_name(const shield_config_t *cfg, const char *osd_name)
{
    if (!osd_name || !osd_name[0] || cfg->exclude_name_count == 0)
        return 0;
    char low[128];
    size_t i;
    for (i = 0; i < sizeof(low) - 1 && osd_name[i]; i++)
        low[i] = (char)tolower((unsigned char)osd_name[i]);
    low[i] = '\0';
    for (int j = 0; j < cfg->exclude_name_count; j++) {
        if (strstr(low, cfg->exclude_names[j]) != NULL)
            return 1;
    }
    return 0;
}

int webos_get_arc_port(void)
{
    static int cached = -1;
    if (cached > 0)
        return cached;

    json_val_t *jcfg = luna_call("com.webos.service.config/getConfigs",
                                 "{\"configNames\":[\"system.arcPort\"]}");
    if (!jcfg)
        return 0;

    int port = 0;
    const json_val_t *cfgs = json_obj_get(jcfg, "configs");
    if (cfgs) {
        int p = json_as_int(json_obj_get(cfgs, "system.arcPort"), 0);
        if (p >= 1 && p <= 4) {
            port = p;
            cached = p;
        }
    }
    json_free(jcfg);
    return port;
}

static int v4l2_set_hdmi_hpd(int fd, int port, uint32_t hpd_state)
{
    struct v4l2_ext_hdmi_hpd_abi hpd;
    hpd.port = (uint32_t)port;
    hpd.hpd_state = hpd_state;

    struct v4l2_ext_control_abi ctrl;
    memset(&ctrl, 0, sizeof(ctrl));
    ctrl.id = LG_V4L2_CID_HDMI_HPD;
    ctrl.size = (uint32_t)sizeof(hpd);
    ctrl.ptr = &hpd;

    struct v4l2_ext_controls_abi ctrls;
    memset(&ctrls, 0, sizeof(ctrls));
    ctrls.ctrl_class = LG_V4L2_CTRL_CLASS_USER;
    ctrls.count = 1u;
    ctrls.controls = &ctrl;

    if (ioctl(fd, LG_VIDIOC_S_EXT_CTRLS, &ctrls) < 0)
        return -errno;
    return 0;
}

int webos_arc_hpd_kick(int port)
{
    if (port < 1 || port > 4)
        return -EINVAL;

    int fd = open(LG_V4L2_HDMI_DEV, O_RDWR | O_CLOEXEC);
    if (fd < 0)
        return -errno;

    /*
     * Use an explicit 3000ms HPD LOW -> HIGH pulse (state 0 -> 1) instead of the kernel's
     * short 700ms restart (state 2). Stuck eARC/CEC receivers (e.g. dw-hdmi in [eARC] read
     * cap err + LA-5 NACK loops) require a multi-second HPD drop to reinitialize cleanly.
     * Fall back to state 2 if a driver rejects explicit state 0.
     */
    int rc = v4l2_set_hdmi_hpd(fd, port, 0u);
    if (rc != 0) {
        rc = v4l2_set_hdmi_hpd(fd, port, 2u);
        close(fd);
        return rc;
    }

    uint64_t end_ms = now_ms() + 3000ULL;
    while (1) {
        uint64_t cur = now_ms();
        if (cur >= end_ms)
            break;
        uint64_t rem = end_ms - cur;
        struct timespec ts;
        ts.tv_sec = (time_t)(rem / 1000ULL);
        ts.tv_nsec = (long)((rem % 1000ULL) * 1000000ULL);
        nanosleep(&ts, NULL);
    }

    rc = v4l2_set_hdmi_hpd(fd, port, 1u);
    close(fd);
    return rc;
}

void webos_inspect_route(const shield_config_t *cfg, route_state_t *out)
{
    memset(out, 0, sizeof(*out));
    out->active_la = -1;

    /* 1. TV power state */
    json_val_t *jpwr = luna_call("com.webos.service.tvpower/power/getPowerState", "{}");
    const char *pwr = json_as_str(json_obj_get(jpwr, "state"), "");
    if (strcmp(pwr, "Active") != 0) {
        snprintf(out->summary, sizeof(out->summary), "power=%s", pwr[0] ? pwr : "unknown");
        json_free(jpwr);
        return;
    }
    json_free(jpwr);
    out->tv_active = 1;

    /* 2. Audio output must be external_arc */
    json_val_t *jsout = luna_call("com.webos.service.audio/getSoundOutput", "{}");
    const char *sout = json_as_str(json_obj_get(jsout, "soundOutput"), "");
    if (strcmp(sout, "external_arc") != 0) {
        snprintf(out->summary, sizeof(out->summary), "soundOutput=%s", sout[0] ? sout : "unknown");
        json_free(jsout);
        return;
    }
    json_free(jsout);
    out->sound_arc = 1;
    out->arc_port = webos_get_arc_port();

    /* 3. Current input */
    char cur_in[64] = "";
    json_val_t *jcur = luna_call("com.webos.service.eim/getCurrentInput", "{}");
    const char *ci = json_as_str(json_obj_get(jcur, "mainInputSourceId"), "");
    snprintf(cur_in, sizeof(cur_in), "%s", ci);
    json_free(jcur);

    if (cfg->only_active_input && (!cur_in[0] || is_excluded_input(cfg, cur_in))) {
        snprintf(out->summary, sizeof(out->summary), "excluded_or_non_hdmi_input=%s",
                 cur_in[0] ? cur_in : "none");
        return;
    }

    /* 4. Full input + SIMPLINK + HPD scan across ALL HDMI ports */
    json_val_t *jst = luna_call("com.webos.service.eim/getAllInputStatus", "{}");
    if (!jst) {
        snprintf(out->summary, sizeof(out->summary), "eim_unavailable input=%s",
                 cur_in[0] ? cur_in : "app");
        return;
    }

    /*
     * Note: do NOT reject solely on top-level arcDevice==false. On LG webOS with eARC
     * (especially after hot-plug or Quick Start+ resume), eim/getAllInputStatus often
     * reports arcDevice=false while soundOutput=="external_arc", arcDevicePower==0, and
     * the AVR's SIMPLINK LA-5 entry is live and hdmiPlugIn==true on the ARC port.
     * Rely on soundOutput=="external_arc" + plugged SIMPLINK LA-5 + dead-AVR CEC ping.
     */
    const json_val_t *jarc = json_obj_get(jst, "arcDevice");
    int arc_flag = (jarc && jarc->type == JSON_BOOL) ? (jarc->u.b ? 1 : 0) : -1;

    const json_val_t *devs = json_obj_get(jst, "devices");
    int avr_found = 0;
    char avr_unplugged_port[32] = "";
    char src_list[192] = "";
    int src_list_pos = 0;

    if (devs && devs->type == JSON_ARR) {
        for (size_t di = 0; di < devs->u.arr.len; di++) {
            const json_val_t *dev = devs->u.arr.items[di];
            const char *dev_id = json_as_str(json_obj_get(dev, "id"), "");
            int dev_port = json_as_int(json_obj_get(dev, "port"), 0);
            int dev_excl = is_excluded_input(cfg, dev_id);

            const json_val_t *jplug = json_obj_get(dev, "hdmiPlugIn");
            const json_val_t *jconn = json_obj_get(dev, "connected");
            int dev_plugged = 1;
            if (jplug && jplug->type == JSON_BOOL && !jplug->u.b) dev_plugged = 0;
            if (jconn && jconn->type == JSON_BOOL && !jconn->u.b) dev_plugged = 0;

            if (dev_port >= 1 && dev_port <= 4) {
                if (dev_plugged)
                    out->plugged_port_mask |= (1u << dev_port);
                if (cur_in[0] && strcmp(dev_id, cur_in) == 0)
                    out->active_port = dev_port;
            }

            if (out->arc_port > 0 && dev_port == out->arc_port && dev_plugged)
                out->arc_port_plugged = 1;

            if (cfg->exclude_name_count == 0 && dev_plugged && !dev_excl &&
                dev_port >= 1 && dev_port <= 4) {
                int last_la = json_as_int(json_obj_get(dev, "lastUniqueId"), -1);
                if (last_la >= 1 && last_la <= 14 && last_la != 5 &&
                    (!cfg->only_active_input || strcmp(dev_id, cur_in) == 0)) {
                    out->hint_la_mask |= (1u << last_la);
                    out->hint_la_port[last_la] = (uint8_t)dev_port;
                }
            }

            const json_val_t *subs = json_obj_get(dev, "subList");
            if (!subs || subs->type != JSON_ARR)
                continue;

            for (size_t si = 0; si < subs->u.arr.len; si++) {
                const json_val_t *sub = subs->u.arr.items[si];
                const char *sid = json_as_str(json_obj_get(sub, "id"), "");
                if (strcmp(sid, "SIMPLINK") != 0)
                    continue;

                int la = json_as_int(json_obj_get(sub, "uniqueId"), -1);
                int pa = json_as_int(json_obj_get(sub, "physicalAddress"), 0);
                const char *osd = json_as_str(json_obj_get(sub, "osdName"), "");

                if (la == 5) {
                    if (!dev_plugged) {
                        snprintf(avr_unplugged_port, sizeof(avr_unplugged_port), "%s", dev_id);
                        continue;
                    }
                    avr_found = 1;
                    out->avr_found = 1;
                    if (out->arc_port == 0 && dev_port >= 1 && dev_port <= 4)
                        out->arc_port = dev_port;
                    if (dev_plugged)
                        out->arc_port_plugged = 1;
                    snprintf(out->avr_port, sizeof(out->avr_port), "%s", dev_id);
                    if (pa > 0) out->avr_pa = (uint16_t)pa;
                    snprintf(out->avr_name, sizeof(out->avr_name), "%s", osd[0] ? osd : "AVR");
                    continue;
                }

                if (la < 1 || la > 14) continue;
                if (dev_excl || !dev_plugged) continue;
                if (cfg->only_active_input && strcmp(dev_id, cur_in) != 0) continue;
                if (is_excluded_name(cfg, osd)) continue;

                uint32_t bit = (1u << la);
                if (!(out->src_la_mask & bit)) {
                    out->src_la_mask |= bit;
                    if (dev_port >= 1 && dev_port <= 4)
                        out->src_la_port[la] = (uint8_t)dev_port;
                    if (src_list_pos < (int)sizeof(src_list) - 24) {
                        src_list_pos += snprintf(src_list + src_list_pos,
                                                 sizeof(src_list) - (size_t)src_list_pos,
                                                 "%s%s(la=%d@%s)",
                                                 src_list_pos ? ", " : "",
                                                 osd[0] ? osd : "SRC", la, dev_id);
                    }
                }
                if (strcmp(dev_id, cur_in) == 0 && out->active_la < 0)
                    out->active_la = la;
            }
        }
    }

    json_free(jst);

    if (!avr_found) {
        if (avr_unplugged_port[0]) {
            snprintf(out->summary, sizeof(out->summary), "avr_unplugged port=%s input=%s",
                     avr_unplugged_port, cur_in[0] ? cur_in : "app");
        } else if (arc_flag == 0) {
            snprintf(out->summary, sizeof(out->summary), "no_avr_la5 arcDevice=false input=%s",
                     cur_in[0] ? cur_in : "app");
        } else {
            snprintf(out->summary, sizeof(out->summary), "no_avr_la5 input=%s",
                     cur_in[0] ? cur_in : "app");
        }
        return;
    }

    if (out->src_la_mask == 0) {
        snprintf(out->summary, sizeof(out->summary), "no_simplink_sources input=%s avr=%s@%s",
                 cur_in[0] ? cur_in : "app", out->avr_name, out->avr_port);
        return;
    }

    out->armed = 1;
    snprintf(out->summary, sizeof(out->summary),
             "ACTIVE input=%.32s avr=%.32s@%.16s(pa=0x%04x) mask=0x%x sources=[%.170s]",
             cur_in[0] ? cur_in : "app", out->avr_name, out->avr_port,
             (unsigned)out->avr_pa, out->src_la_mask, src_list);
}
