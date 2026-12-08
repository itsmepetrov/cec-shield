#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "cec_shield.h"

#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static volatile int g_stop_flag = 0;
static volatile int g_dump_flag = 0;

static void on_term(int sig)
{
    (void)sig;
    g_stop_flag = 1;
}

static void on_usr1(int sig)
{
    (void)sig;
    g_dump_flag = 1;
}

static void daemonize(void)
{
    pid_t p = fork();
    if (p < 0) _exit(1);
    if (p > 0) _exit(0);
    setsid();
    p = fork();
    if (p < 0) _exit(1);
    if (p > 0) _exit(0);

    int dn = open("/dev/null", O_RDWR);
    if (dn >= 0) {
        dup2(dn, 0);
        dup2(dn, 1);
        dup2(dn, 2);
        if (dn > 2) close(dn);
    }
}

static void get_exe_dir(const char *argv0, char *out, size_t sz)
{
    char buf[512];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = '\0';
        snprintf(out, sz, "%s", dirname(buf));
        return;
    }
    if (argv0 && argv0[0]) {
        snprintf(buf, sizeof(buf), "%s", argv0);
        snprintf(out, sz, "%s", dirname(buf));
        return;
    }
    snprintf(out, sz, ".");
}

static void format_stats(const shield_stats_t *st, const char *bname, char *buf, size_t sz)
{
    uint32_t whole = st->step_size_x10 / 10u;
    uint32_t frac  = st->step_size_x10 % 10u;
    snprintf(buf, sz,
             "armed=%u dead=%u backend=%s mask=0x%x frames=%u src2avr=%u resc=%u nat_ack=%u nack=%u "
             "replay_ok=%u(fail=%u,coal=%u) spoof_ok=%u(fail=%u) tv0=%u "
             "prof=0x%x step=%u.%u%% ann=%u shared_gaps=%u max_gap=%uus rt_mask=0x%x vol=0x%02x",
             st->armed, st->avr_dead, bname, st->src_la_mask,
             st->frames_total, st->src_to_avr_frames,
             st->rescued_bytes, st->native_ack_bytes, st->nack_bytes,
             st->replay_ok, st->replay_fail, st->replay_coalesced,
             st->spoof_tx_ok, st->spoof_tx_fail, st->tv0_fallbacks,
             st->avr_profile_mask, whole, frac, st->avr_announce_seq,
             st->shared_gaps, st->max_gap_us, st->rt_ok_mask, st->last_vol_byte);
}

static int is_generic_avr_name(const char *s)
{
    return !s || !s[0] || strcmp(s, "AVR") == 0;
}

static uint64_t mono_sec(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec;
}

static void print_usage(const char *prog)
{
    fprintf(stderr,
            "cec-shield v%s — Universal Pure HDMI-CEC ACK Shield for Realtek RTD LG webOS TVs\n"
            "Usage: %s [--daemon] [--config=PATH] [--backend=cec|http|exec] [--verbose] [--check] [--version]\n",
            CEC_SHIELD_VERSION, prog);
}

int main(int argc, char **argv)
{
    int opt_daemon = 0;
    int opt_verbose = 0;
    int opt_check = 0;
    const char *opt_config = NULL;
    const char *opt_backend = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--daemon") == 0) {
            opt_daemon = 1;
        } else if (strcmp(argv[i], "--verbose") == 0) {
            opt_verbose = 1;
        } else if (strcmp(argv[i], "--check") == 0 || strcmp(argv[i], "--check-platform") == 0) {
            opt_check = 1;
        } else if (strcmp(argv[i], "--version") == 0 || strcmp(argv[i], "-v") == 0) {
            printf("cec-shield %s\n", CEC_SHIELD_VERSION);
            return 0;
        } else if (strncmp(argv[i], "--config=", 9) == 0) {
            opt_config = argv[i] + 9;
        } else if (strncmp(argv[i], "--backend=", 10) == 0) {
            opt_backend = argv[i] + 10;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "unknown option: %s\n", argv[i]);
            print_usage(argv[0]);
            return 2;
        }
    }

    char exe_dir[256];
    get_exe_dir(argv[0], exe_dir, sizeof(exe_dir));

    if (opt_check) {
        rtk_platform_t plat;
        char err[256] = "";
        if (rtk_discover_platform(&plat, err, sizeof(err)) != 0) {
            fprintf(stderr, "platform check FAILED: %s\n", err);
            return 2;
        }
        printf("platform OK: dev=%s base=0x%08x cr0=0x%08x kernel=%s arch=%s\n",
               plat.dev_name, plat.phys_base, plat.cr0_initial, plat.kernel, plat.arch);
        shield_config_t cfg;
        if (config_load(&cfg, exe_dir, opt_config, opt_backend, opt_verbose, err, sizeof(err)) != 0) {
            fprintf(stderr, "config check FAILED: %s\n", err);
            return 2;
        }
        printf("config OK: backend=%s fallback_to_cec=%d tv0=%s cfg=%s\n",
               backend_name_str(cfg.backend), cfg.fallback_to_cec,
               cfg.tv0_mode == TV0_MODE_OFF ? "off" : "auto",
               cfg.loaded_path[0] ? cfg.loaded_path : "defaults");
        config_free(&cfg);
        return 0;
    }

    mkdir(RUN_DIR, 0755);

    if (opt_daemon)
        daemonize();

    int lock_fd = open(LOCK_FILE, O_CREAT | O_RDWR, 0600);
    if (lock_fd < 0)
        return 1;
    if (flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
        close(lock_fd);
        return 1;
    }

    char pid_str[32];
    int pid_len = snprintf(pid_str, sizeof(pid_str), "%d\n", (int)getpid());
    if (ftruncate(lock_fd, 0) == 0) {
        ssize_t w = write(lock_fd, pid_str, (size_t)pid_len);
        (void)w;
    }
    FILE *pf = fopen(PID_FILE, "w");
    if (pf) {
        fwrite(pid_str, 1, (size_t)pid_len, pf);
        fclose(pf);
    }

    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);
    signal(SIGUSR1, on_usr1);
    signal(SIGHUP, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);

    shield_config_t cfg;
    char err[256] = "";
    if (config_load(&cfg, exe_dir, opt_config, opt_backend, opt_verbose, err, sizeof(err)) != 0) {
        shield_log("config load failed: %s", err);
        unlink(PID_FILE);
        close(lock_fd);
        return 2;
    }

    shield_log_set_level(cfg.verbose ? 2 : 1);

    rtk_platform_t plat;
    if (rtk_discover_with_retry(&plat, &g_stop_flag, 30, err, sizeof(err)) != 0) {
        shield_log("platform discovery failed: %s", err);
        config_free(&cfg);
        unlink(PID_FILE);
        close(lock_fd);
        return 2;
    }

    int use_ext = (cfg.backend != BACKEND_CEC) ? 1 : 0;
    int rc = cec_engine_start(plat.phys_base, use_ext, cfg.tv0_mode);
    if (rc != 0) {
        shield_log("cec_engine_start failed rc=%d", rc);
        config_free(&cfg);
        unlink(PID_FILE);
        close(lock_fd);
        return 3;
    }

    if (use_ext && ext_backend_start(&cfg, &g_stop_flag) != 0) {
        shield_log("ext_backend_start failed");
        cec_engine_stop();
        config_free(&cfg);
        unlink(PID_FILE);
        close(lock_fd);
        return 3;
    }

    const char *bname = backend_name_str(cfg.backend);
    shield_log("cec-shield v%s started (pid=%d dev=%s base=0x%08x cr0=0x%08x kernel=%s arch=%s backend=%s tv0=%s cfg=%s log=%d)",
               CEC_SHIELD_VERSION, (int)getpid(), plat.dev_name, plat.phys_base, plat.cr0_initial,
               plat.kernel, plat.arch, bname,
               cfg.tv0_mode == TV0_MODE_OFF ? "off" : "auto",
               cfg.loaded_path[0] ? cfg.loaded_path : "defaults",
               shield_log_get_level());

    char prev_summary[320] = "";
    int was_armed = 0;
    char prev_avr_port[32] = "";
    char prev_avr_name[64] = "";
    uint16_t prev_avr_pa = 0;
    uint32_t nudged_mask = 0;
    uint32_t prev_announce_seq = 0;

    static const uint64_t reprobe_delays[3] = { 3, 8, 20 };
    int reprobe_idx = 0;
    uint64_t next_reprobe_at = 0;
    uint64_t last_stats_log = mono_sec();

    /* Core bits expected from any CEC 1.4/2.0 AVR: PA(0x01)|VID(0x02)|VER(0x04)|SAM(0x10)|VOL(0x20) */
    const uint32_t IDEAL_PROFILE_MASK = 0x37u;

    while (!g_stop_flag) {
        uint64_t now_s = mono_sec();
        route_state_t rt;
        webos_inspect_route(&cfg, &rt);

        int name_changed = (!is_generic_avr_name(rt.avr_name) &&
                            !is_generic_avr_name(prev_avr_name) &&
                            strcmp(rt.avr_name, prev_avr_name) != 0);
        int avr_swapped = (rt.armed && was_armed && prev_avr_port[0] &&
                           (strcmp(rt.avr_port, prev_avr_port) != 0 ||
                            rt.avr_pa != prev_avr_pa ||
                            name_changed));
        if ((was_armed && !rt.armed) || avr_swapped) {
            cec_engine_reset_avr_profile();
            nudged_mask = 0;
            reprobe_idx = 0;
            next_reprobe_at = 0;
        }

        cec_engine_configure(rt.armed, rt.src_la_mask, rt.avr_pa);

        if (strcmp(rt.summary, prev_summary) != 0) {
            shield_log("route: %s (armed=%s)", rt.summary, rt.armed ? "true" : "false");
            snprintf(prev_summary, sizeof(prev_summary), "%s", rt.summary);
        }

        shield_stats_t st_now;
        cec_engine_get_stats(&st_now);

        if (rt.armed && rt.src_la_mask != 0) {
            int need_full_probe = (!was_armed) || avr_swapped;
            if (!need_full_probe && st_now.avr_announce_seq != prev_announce_seq) {
                shield_log("avr reconnect/announce detected (seq=%u) -> refreshing profile",
                           st_now.avr_announce_seq);
                need_full_probe = 1;
            }
            prev_announce_seq = st_now.avr_announce_seq;

            if (need_full_probe) {
                int pmask = cec_engine_probe_avr(1);
                cec_engine_get_stats(&st_now);
                prev_announce_seq = st_now.avr_announce_seq;
                nudged_mask = 0;
                shield_log("armed probe mask=0x%x", pmask);
                if (pmask < 0 || (((uint32_t)pmask) & IDEAL_PROFILE_MASK) != IDEAL_PROFILE_MASK) {
                    reprobe_idx = 0;
                    next_reprobe_at = now_s + reprobe_delays[0];
                } else {
                    next_reprobe_at = 0;
                }
            } else if (next_reprobe_at && now_s >= next_reprobe_at) {
                if ((st_now.avr_profile_mask & IDEAL_PROFILE_MASK) == IDEAL_PROFILE_MASK) {
                    next_reprobe_at = 0;
                } else {
                    int pmask = cec_engine_probe_avr(0);
                    shield_log("deferred reprobe #%d mask=0x%x", reprobe_idx + 1, pmask);
                    if (pmask >= 0 && (((uint32_t)pmask) & IDEAL_PROFILE_MASK) == IDEAL_PROFILE_MASK) {
                        next_reprobe_at = 0;
                        nudged_mask = 0;
                    } else {
                        reprobe_idx++;
                        if (reprobe_idx < 3)
                            next_reprobe_at = now_s + reprobe_delays[reprobe_idx];
                        else
                            next_reprobe_at = 0;
                    }
                }
            }

            if (!st_now.avr_dead) {
                uint32_t new_mask = rt.src_la_mask & (~nudged_mask);
                if (new_mask) {
                    int order[16];
                    int ocnt = 0;
                    if (rt.active_la >= 1 && rt.active_la <= 14 && ((new_mask >> rt.active_la) & 1u))
                        order[ocnt++] = rt.active_la;
                    for (int la = 1; la <= 14; la++) {
                        if (la != 5 && la != rt.active_la && ((new_mask >> la) & 1u))
                            order[ocnt++] = la;
                    }
                    for (int i = 0; i < ocnt && !g_stop_flag; i++) {
                        int la = order[i];
                        int nrc = cec_engine_nudge_avr(la);
                        shield_log("nudge 5%x:7e:01+7a rc=%d", la, nrc);
                        nudged_mask |= (1u << la);
                        struct timespec gap = { 0, 60000000 }; /* 60ms */
                        nanosleep(&gap, NULL);
                    }
                }
            }
        } else {
            nudged_mask = 0;
            next_reprobe_at = 0;
            prev_announce_seq = st_now.avr_announce_seq;
        }

        was_armed = rt.armed;
        if (rt.armed) {
            snprintf(prev_avr_port, sizeof(prev_avr_port), "%s", rt.avr_port);
            snprintf(prev_avr_name, sizeof(prev_avr_name), "%s", rt.avr_name);
            prev_avr_pa = rt.avr_pa;
        } else {
            prev_avr_port[0] = '\0';
            prev_avr_name[0] = '\0';
            prev_avr_pa = 0;
        }

        if (g_dump_flag || (now_s - last_stats_log >= 300)) {
            g_dump_flag = 0;
            last_stats_log = now_s;
            shield_stats_t st;
            cec_engine_get_stats(&st);
            char sbuf[320];
            format_stats(&st, bname, sbuf, sizeof(sbuf));
            shield_log("stats: %s", sbuf);
        }

        for (int i = 0; i < 20; i++) {
            if (g_stop_flag || g_dump_flag)
                break;
            struct timespec ts = { 0, 100000000 }; /* 100ms */
            nanosleep(&ts, NULL);
        }
    }

    g_stop_flag = 1;
    shield_stats_t st_final;
    cec_engine_get_stats(&st_final);
    char sbuf[320];
    format_stats(&st_final, bname, sbuf, sizeof(sbuf));
    shield_log("stopping; final stats: %s", sbuf);

    cec_engine_stop();
    ext_backend_stop();
    config_free(&cfg);
    unlink(PID_FILE);
    close(lock_fd);
    return 0;
}
