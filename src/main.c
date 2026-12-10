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

static void format_stats(const shield_stats_t *st, const char *bname, uint32_t hpd_kicks,
                         char *buf, size_t sz)
{
    uint32_t whole = st->step_size_x10 / 10u;
    uint32_t frac  = st->step_size_x10 % 10u;
    snprintf(buf, sz,
             "armed=%u dead=%u backend=%s mask=0x%x frames=%u src2avr=%u resc=%u nat_ack=%u nack=%u "
             "replay_ok=%u(fail=%u,coal=%u) spoof_ok=%u(fail=%u) tv0=%u "
             "prof=0x%x step=%u.%u%% ann=%u hpd=%u shared_gaps=%u max_gap=%uus rt_mask=0x%x vol=0x%02x",
             st->armed, st->avr_dead, bname, st->src_la_mask,
             st->frames_total, st->src_to_avr_frames,
             st->rescued_bytes, st->native_ack_bytes, st->nack_bytes,
             st->replay_ok, st->replay_fail, st->replay_coalesced,
             st->spoof_tx_ok, st->spoof_tx_fail, st->tv0_fallbacks,
             st->avr_profile_mask, whole, frac, st->avr_announce_seq, hpd_kicks,
             st->shared_gaps, st->max_gap_us, st->rt_ok_mask, st->last_vol_byte);
}

static uint64_t mono_sec(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec;
}

static void sup_configure(void *ctx, int armed, uint32_t src_la_mask, uint16_t avr_pa_hint)
{
    (void)ctx;
    cec_engine_configure(armed, src_la_mask, avr_pa_hint);
}

static void sup_reset_avr_profile(void *ctx)
{
    (void)ctx;
    cec_engine_reset_avr_profile();
}

static void sup_invalidate_dynamic(void *ctx)
{
    (void)ctx;
    cec_engine_invalidate_dynamic_state();
}

static int sup_probe_avr(void *ctx, int mode)
{
    (void)ctx;
    return cec_engine_probe_avr(mode);
}

static int sup_nudge_avr(void *ctx, int src_la)
{
    (void)ctx;
    return cec_engine_nudge_avr(src_la);
}

static int sup_poll_la(void *ctx, int la)
{
    (void)ctx;
    return cec_engine_poll_la(la);
}

static void sup_get_stats(void *ctx, shield_stats_t *out)
{
    (void)ctx;
    cec_engine_get_stats(out);
}

static int sup_hpd_kick(void *ctx, int port)
{
    (void)ctx;
    return webos_arc_hpd_kick(port);
}

static void sup_sleep_ms(void *ctx, int ms)
{
    (void)ctx;
    if (ms <= 0)
        return;
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

static const supervisor_ops_t g_sup_ops = {
    .configure          = sup_configure,
    .reset_avr_profile  = sup_reset_avr_profile,
    .invalidate_dynamic = sup_invalidate_dynamic,
    .probe_avr          = sup_probe_avr,
    .nudge_avr          = sup_nudge_avr,
    .poll_la            = sup_poll_la,
    .get_stats          = sup_get_stats,
    .hpd_kick           = sup_hpd_kick,
    .sleep_ms           = sup_sleep_ms,
};

static void print_usage(const char *prog)
{
    fprintf(stderr,
            "cec-shield v%s — Universal Pure HDMI-CEC ACK Shield for Realtek RTD LG webOS TVs\n"
            "Usage: %s [--daemon] [--config=PATH] [--backend=cec|http|exec] [--verbose] [--check] [--hpd-kick] [--version]\n",
            CEC_SHIELD_VERSION, prog);
}

int main(int argc, char **argv)
{
    int opt_daemon = 0;
    int opt_verbose = 0;
    int opt_check = 0;
    int opt_hpd_kick = 0;
    const char *opt_config = NULL;
    const char *opt_backend = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--daemon") == 0) {
            opt_daemon = 1;
        } else if (strcmp(argv[i], "--verbose") == 0) {
            opt_verbose = 1;
        } else if (strcmp(argv[i], "--check") == 0 || strcmp(argv[i], "--check-platform") == 0) {
            opt_check = 1;
        } else if (strcmp(argv[i], "--hpd-kick") == 0) {
            opt_hpd_kick = 1;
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
        printf("config OK: backend=%s fallback_to_cec=%d tv0=%s auto_hpd_recover=%d arc_port=%d cfg=%s\n",
               backend_name_str(cfg.backend), cfg.fallback_to_cec,
               cfg.tv0_mode == TV0_MODE_OFF ? "off" : "auto",
               cfg.auto_hpd_recover, webos_get_arc_port(),
               cfg.loaded_path[0] ? cfg.loaded_path : "defaults");
        config_free(&cfg);
        return 0;
    }

    if (opt_hpd_kick) {
        int port = webos_get_arc_port();
        if (port < 1 || port > 4) {
            fprintf(stderr, "hpd-kick FAILED: could not discover system.arcPort\n");
            return 2;
        }
        int krc = webos_arc_hpd_kick(port);
        if (krc != 0) {
            fprintf(stderr, "hpd-kick FAILED on HDMI_%d: rc=%d\n", port, krc);
            return 1;
        }
        printf("hpd-kick OK: restarted HPD on HDMI_%d\n", port);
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
    shield_log("cec-shield v%s started (pid=%d dev=%s base=0x%08x cr0=0x%08x kernel=%s arch=%s backend=%s tv0=%s hpd_rec=%d cfg=%s log=%d)",
               CEC_SHIELD_VERSION, (int)getpid(), plat.dev_name, plat.phys_base, plat.cr0_initial,
               plat.kernel, plat.arch, bname,
               cfg.tv0_mode == TV0_MODE_OFF ? "off" : "auto",
               cfg.auto_hpd_recover,
               cfg.loaded_path[0] ? cfg.loaded_path : "defaults",
               shield_log_get_level());

    route_supervisor_t sup;
    supervisor_init(&sup, &g_sup_ops, NULL);
    uint64_t last_stats_log = mono_sec();

    while (!g_stop_flag) {
        uint64_t now_s = mono_sec();
        route_state_t rt;
        webos_inspect_route(&cfg, &rt);

        supervisor_step(&sup, &cfg, now_s, &rt, &g_stop_flag);

        if (g_dump_flag || (now_s - last_stats_log >= 300)) {
            g_dump_flag = 0;
            last_stats_log = now_s;
            shield_stats_t st;
            cec_engine_get_stats(&st);
            char sbuf[352];
            format_stats(&st, bname, sup.total_hpd_kicks, sbuf, sizeof(sbuf));
            shield_log("stats: %s", sbuf);
        }

        int poll_ms = supervisor_next_poll_ms(&sup, mono_sec());
        int slices = poll_ms / 100;
        if (slices < 1)
            slices = 1;
        for (int i = 0; i < slices; i++) {
            if (g_stop_flag || g_dump_flag)
                break;
            struct timespec ts = { 0, 100000000 }; /* 100ms */
            nanosleep(&ts, NULL);
        }
    }

    g_stop_flag = 1;
    shield_stats_t st_final;
    cec_engine_get_stats(&st_final);
    char sbuf[352];
    format_stats(&st_final, bname, sup.total_hpd_kicks, sbuf, sizeof(sbuf));
    shield_log("stopping; final stats: %s", sbuf);

    cec_engine_stop();
    ext_backend_stop();
    config_free(&cfg);
    unlink(PID_FILE);
    close(lock_fd);
    return 0;
}
