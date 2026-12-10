#ifndef CEC_SHIELD_H
#define CEC_SHIELD_H

#include <stddef.h>
#include <stdint.h>

#define CEC_SHIELD_VERSION "1.2.0"

#define RUN_DIR    "/run/cec-shield"
#define LOCK_FILE  "/run/cec-shield/lock"
#define PID_FILE   "/run/cec-shield/pid"
#define LOG_FILE   "/run/cec-shield/events.log"
#define LOG_FILE_1 "/run/cec-shield/events.log.1"

#define BACKEND_CEC  0
#define BACKEND_HTTP 1
#define BACKEND_EXEC 2

#define TV0_MODE_OFF  0
#define TV0_MODE_AUTO 1

#define MAX_EXCLUDES     16
#define MAX_HEADERS      12
#define MAX_EXEC_ARGS    16
#define MAX_STR_SHORT    64
#define MAX_STR_MED      256
#define MAX_STR_URL      512
#define MAX_STR_BODY     1024

/* ==================== Logger (log.c) ==================== */

void shield_log_set_level(int level);
int  shield_log_get_level(void);
void shield_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void shield_log_v(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* ==================== Minimal JSON DOM (json.c) ==================== */

typedef enum {
    JSON_NULL = 0,
    JSON_BOOL,
    JSON_NUM,
    JSON_STR,
    JSON_ARR,
    JSON_OBJ
} json_type_t;

typedef struct json_val json_val_t;

typedef struct {
    char       *key;
    json_val_t *val;
} json_pair_t;

struct json_val {
    json_type_t type;
    union {
        int    b;
        struct {
            int64_t i64;
            int32_t milli; /* value * 1000 for decimals like 0.53 -> 530 */
            char    raw[32];
        } num;
        char  *str;
        struct {
            json_val_t **items;
            size_t       len;
            size_t       cap;
        } arr;
        struct {
            json_pair_t *pairs;
            size_t       len;
            size_t       cap;
        } obj;
    } u;
};

json_val_t       *json_parse(const char *src);
void              json_free(json_val_t *v);
const json_val_t *json_obj_get(const json_val_t *obj, const char *key);
const json_val_t *json_path_get(const json_val_t *root, const char *dot_path);
const char       *json_as_str(const json_val_t *v, const char *def);
int               json_as_int(const json_val_t *v, int def);
int32_t           json_as_milli(const json_val_t *v, int32_t def);
int               json_as_bool(const json_val_t *v, int def);
int32_t           parse_fixed_milli(const char *s, int *ok);
/* Serialize a JSON value compactly into dst (for HTTP JSON bodies); returns bytes written or -1 */
int               json_stringify(const json_val_t *v, char *dst, size_t dst_sz);

/* ==================== Configuration (config.c) ==================== */

typedef struct {
    char key[MAX_STR_SHORT];
    char val[MAX_STR_MED];
} http_header_t;

typedef struct {
    int           configured;
    char          method[16];
    char          url[MAX_STR_URL];
    char          body[MAX_STR_BODY];
    int           body_is_json;
    int           timeout_ms;        /* 0 = inherit global */
    int           verify_ssl;        /* -1 = inherit global, 0 = false, 1 = true */
    http_header_t headers[MAX_HEADERS];
    int           header_count;
    char          volume_regex[MAX_STR_MED];
    char          mute_regex[MAX_STR_MED];
    char          volume_json_path[MAX_STR_MED];
    char          mute_json_path[MAX_STR_MED];
    int32_t       volume_scale_milli; /* 0 = inherit; 1000 = 1.0, 100000 = 100.0 */
    int32_t       volume_max;         /* 0 = inherit */
} http_endpoint_t;

typedef struct {
    int             timeout_ms;
    int             verify_ssl;
    http_header_t   headers[MAX_HEADERS];
    int             header_count;
    http_endpoint_t vol_up;
    http_endpoint_t vol_down;
    http_endpoint_t mute_toggle;
    http_endpoint_t mute_on;
    http_endpoint_t mute_off;
    http_endpoint_t status;
    char            volume_regex[MAX_STR_MED];
    char            mute_regex[MAX_STR_MED];
    char            volume_json_path[MAX_STR_MED];
    char            mute_json_path[MAX_STR_MED];
    int32_t         volume_scale_milli;
    int32_t         volume_max;
} http_config_t;

typedef struct {
    char   *argv[MAX_EXEC_ARGS];
    int     argc;
    int     timeout_ms;
    char    volume_regex[MAX_STR_MED];
    char    mute_regex[MAX_STR_MED];
    char    volume_json_path[MAX_STR_MED];
    char    mute_json_path[MAX_STR_MED];
    int32_t volume_scale_milli;
    int32_t volume_max;
} exec_config_t;

typedef struct {
    int           backend;           /* BACKEND_CEC / BACKEND_HTTP / BACKEND_EXEC */
    int           fallback_to_cec;   /* default 1 */
    int           tv0_mode;          /* TV0_MODE_AUTO / TV0_MODE_OFF */
    int           only_active_input; /* default 0 */
    int           auto_hpd_recover;  /* default 1: software ARC HPD restart if LA-5 unresponsive */
    int           verbose;           /* default 0 */
    char          exclude_inputs[MAX_EXCLUDES][MAX_STR_SHORT];
    int           exclude_input_count;
    char          exclude_names[MAX_EXCLUDES][MAX_STR_SHORT];
    int           exclude_name_count;
    http_config_t http;
    exec_config_t exec;
    char          loaded_path[MAX_STR_MED];
} shield_config_t;

void        config_init_defaults(shield_config_t *cfg);
void        config_free(shield_config_t *cfg);
int         config_load(shield_config_t *cfg, const char *exe_dir, const char *cli_path,
                        const char *cli_backend, int cli_verbose, char *err_buf, size_t err_sz);
const char *backend_name_str(int backend);

/* ==================== Realtek Platform Discovery (platform_rtk.c) ==================== */

typedef struct {
    uint32_t phys_base;
    uint32_t cr0_initial;
    char     dev_name[64];
    char     kernel[64];
    char     arch[32];
} rtk_platform_t;

int rtk_discover_platform(rtk_platform_t *out, char *err_buf, size_t err_sz);
int rtk_discover_with_retry(rtk_platform_t *out, volatile int *stop_flag, int max_wait_s,
                            char *err_buf, size_t err_sz);

/* ==================== webOS Route Monitor (webos_route.c) ==================== */

typedef struct {
    int      armed;             /* 1 if live EIM snapshot has both AVR LA-5 and >=1 source */
    int      tv_active;
    int      sound_arc;
    int      avr_found;
    int      arc_port;          /* 1..4 from webOS system.arcPort (0 if unknown) */
    int      arc_port_plugged;  /* 1 if HDMI_<arc_port> is physically plugged in */
    uint32_t plugged_port_mask; /* bit (1u << port) for each plugged HDMI port 1..4 */
    uint32_t src_la_mask;       /* live SIMPLINK source LA bitmask (bits 1..14 excl. 5) */
    uint8_t  src_la_port[16];   /* HDMI port (1..4) owning each LA in src_la_mask */
    uint32_t hint_la_mask;      /* fallback LA bitmask from lastUniqueId on plugged ports */
    uint8_t  hint_la_port[16];  /* HDMI port (1..4) owning each LA in hint_la_mask */
    uint16_t avr_pa;
    int      active_la;
    int      active_port;       /* 1..4 if current input is HDMI_1..4, else 0 */
    char     avr_port[32];
    char     avr_name[64];
    char     summary[320];
} route_state_t;

void webos_inspect_route(const shield_config_t *cfg, route_state_t *out);
int  webos_get_arc_port(void);
int  webos_arc_hpd_kick(int port);

/* ==================== Core CEC Engine (cec_engine.c) ==================== */

#define PROBE_DYNAMIC_ONLY 0    /* Fast: only 0x7D (SAM) + 0x71 (VOL) */
#define PROBE_MISSING      1    /* Fill missing bits in AVR profile + fresh vol */
#define PROBE_FULL         2    /* All 6 opcodes (cold start / AVR swap / HPD kick) */

typedef struct {
    uint32_t frames_total;
    uint32_t src_to_avr_frames;
    uint32_t rescued_bytes;
    uint32_t native_ack_bytes;
    uint32_t nack_bytes;
    uint32_t replay_ok;
    uint32_t replay_fail;
    uint32_t replay_coalesced;
    uint32_t spoof_tx_ok;
    uint32_t spoof_tx_fail;
    uint32_t tv0_fallbacks;
    uint32_t shared_gaps;
    uint32_t max_gap_us;
    uint32_t rt_ok_mask;
    uint32_t last_vol_byte;
    uint32_t armed;
    uint32_t backend;
    uint32_t avr_profile_mask;
    uint32_t step_size_x10;
    uint32_t src_la_mask;
    uint32_t avr_dead;
    uint32_t avr_announce_seq;
} shield_stats_t;

int  cec_engine_start(uint32_t phys_base, int use_ext_backend, int tv0_mode);
void cec_engine_configure(int armed, uint32_t src_la_mask, uint16_t avr_pa_hint);
void cec_engine_reset_avr_profile(void);
void cec_engine_invalidate_dynamic_state(void);
int  cec_engine_poll_la(int la);
int  cec_engine_probe_avr(int mode);
int  cec_engine_nudge_avr(int src_la);
int  cec_engine_wait_ext_event(int timeout_ms, uint8_t *out_key, int *out_from_tv0);
void cec_engine_update_ext_vol(int level, int mute);
int  cec_engine_get_vol_state(int *out_level, int *out_mute);
void cec_engine_record_ext_result(int ok);
void cec_engine_requeue_cec(uint8_t key);
void cec_engine_get_stats(shield_stats_t *out);
void cec_engine_stop(void);

/* ==================== Route & Recovery Supervisor (supervisor.c) ==================== */

#define SUP_RESCAN_HOLD_MAX_S 20ULL
#define SUP_FAST_POLL_MS      400
#define SUP_STEADY_POLL_MS    2000

typedef enum {
    SUP_IDLE = 0,          /* Disarmed: TV suspended, non-ARC audio, or unplugged */
    SUP_WAKING,            /* TV Active & transitioning (e.g. tv_speaker -> external_arc) */
    SUP_ARMED,             /* Live EIM route active & shielding enabled */
    SUP_RESCAN_HOLD        /* Transient EIM SIMPLINK rescan: holding cached armed route */
} sup_state_t;

typedef struct {
    void (*configure)(void *ctx, int armed, uint32_t src_la_mask, uint16_t avr_pa_hint);
    void (*reset_avr_profile)(void *ctx);
    void (*invalidate_dynamic)(void *ctx);
    int  (*probe_avr)(void *ctx, int mode);
    int  (*nudge_avr)(void *ctx, int src_la);
    int  (*poll_la)(void *ctx, int la);
    void (*get_stats)(void *ctx, shield_stats_t *out);
    int  (*hpd_kick)(void *ctx, int port);
    void (*sleep_ms)(void *ctx, int ms);
} supervisor_ops_t;

typedef struct {
    sup_state_t state;
    int         was_armed;
    int         prev_tv_active;
    int         prev_arc_plugged;
    char        prev_summary[320];

    /* Last confirmed live AVR & source topology (persists across Suspend / EIM rescan) */
    char        avr_port[32];
    char        avr_name[64];
    uint16_t    avr_pa;
    uint32_t    cached_src_mask;
    uint8_t     cached_src_port[16];
    int         cached_active_la;

    /* Transient EIM rescan grace-hold tracking */
    uint64_t    rescan_hold_since_s;
    int         rescan_hold_active;

    /* Nudge & deferred secondary profile probe state */
    uint32_t    nudged_mask;
    uint8_t     nudge_fail_cnt[16];
    uint32_t    prev_announce_seq;
    int         reprobe_idx;
    uint64_t    next_reprobe_at;

    /* Software ARC HPD auto-recovery state */
    uint64_t    unresponsive_since_s;
    uint64_t    last_hpd_kick_s;
    int         hpd_attempts;
    uint32_t    total_hpd_kicks;

    /* Adaptive polling boost window */
    uint64_t    fast_poll_until_s;

    const supervisor_ops_t *ops;
    void                   *ops_ctx;
} route_supervisor_t;

void supervisor_init(route_supervisor_t *sup, const supervisor_ops_t *ops, void *ops_ctx);
void supervisor_step(route_supervisor_t *sup, const shield_config_t *cfg,
                     uint64_t now_s, const route_state_t *rt, volatile int *stop_flag);
int  supervisor_next_poll_ms(const route_supervisor_t *sup, uint64_t now_s);

/* ==================== External HTTP / Exec Backend Worker (ext_backend.c) ==================== */

int  ext_backend_start(const shield_config_t *cfg, volatile int *stop_flag);
void ext_backend_stop(void);

#endif /* CEC_SHIELD_H */
