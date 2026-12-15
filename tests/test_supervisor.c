#define _POSIX_C_SOURCE 200809L

#include "cec_shield.h"

#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* Stub logger so test links standalone with src/supervisor.c */
void shield_log_set_level(int level) { (void)level; }
int  shield_log_get_level(void) { return 1; }
void shield_log(const char *fmt, ...) { (void)fmt; }
void shield_log_v(const char *fmt, ...) { (void)fmt; }

typedef enum {
    EV_CONFIGURE = 1,
    EV_RESET_HARD,
    EV_INVALIDATE_DYN,
    EV_PROBE_DYN,
    EV_PROBE_MISSING,
    EV_PROBE_FULL,
    EV_NUDGE,
    EV_POLL,
    EV_HPD_KICK
} ev_kind_t;

typedef struct {
    int            armed;
    uint32_t       mask;
    uint16_t       pa;
    uint32_t       profile_mask;
    uint32_t       avr_dead;
    uint32_t       announce_seq;

    int            poll_rc;
    int            nudge_rc;
    int            hpd_rc;
    uint32_t       probe_dyn_adds;
    uint32_t       probe_missing_adds;

    int            hard_resets;
    int            soft_invalidates;
    int            dyn_probes;
    int            missing_probes;
    int            full_probes;
    int            nudge_calls;
    int            poll_calls;
    int            hpd_kicks;

    ev_kind_t      events[64];
    int            event_cnt;
} mock_ctx_t;

static void record_ev(mock_ctx_t *m, ev_kind_t k)
{
    if (m->event_cnt < 64)
        m->events[m->event_cnt++] = k;
}

static void m_configure(void *ctx, int armed, uint32_t mask, uint16_t pa)
{
    mock_ctx_t *m = (mock_ctx_t *)ctx;
    m->armed = armed;
    m->mask = mask;
    m->pa = pa;
    if (pa != 0)
        m->profile_mask |= 0x01u;
    record_ev(m, EV_CONFIGURE);
}

static void m_reset_hard(void *ctx)
{
    mock_ctx_t *m = (mock_ctx_t *)ctx;
    m->hard_resets++;
    m->profile_mask = 0;
    m->avr_dead = 0;
    record_ev(m, EV_RESET_HARD);
}

static void m_invalidate_dyn(void *ctx)
{
    mock_ctx_t *m = (mock_ctx_t *)ctx;
    m->soft_invalidates++;
    m->profile_mask &= 0x0Fu;
    m->avr_dead = 0;
    record_ev(m, EV_INVALIDATE_DYN);
}

static int m_probe(void *ctx, int mode)
{
    mock_ctx_t *m = (mock_ctx_t *)ctx;
    if (mode == PROBE_DYNAMIC_ONLY) {
        m->dyn_probes++;
        m->profile_mask |= m->probe_dyn_adds;
        record_ev(m, EV_PROBE_DYN);
    } else if (mode == PROBE_MISSING) {
        m->missing_probes++;
        m->profile_mask |= m->probe_missing_adds;
        record_ev(m, EV_PROBE_MISSING);
    } else {
        m->full_probes++;
        m->profile_mask |= (m->probe_dyn_adds | m->probe_missing_adds);
        record_ev(m, EV_PROBE_FULL);
    }
    return (int)m->profile_mask;
}

static int m_nudge(void *ctx, int la)
{
    mock_ctx_t *m = (mock_ctx_t *)ctx;
    (void)la;
    m->nudge_calls++;
    record_ev(m, EV_NUDGE);
    return m->nudge_rc;
}

static int m_poll(void *ctx, int la)
{
    mock_ctx_t *m = (mock_ctx_t *)ctx;
    (void)la;
    m->poll_calls++;
    record_ev(m, EV_POLL);
    return m->poll_rc;
}

static void m_stats(void *ctx, shield_stats_t *out)
{
    mock_ctx_t *m = (mock_ctx_t *)ctx;
    memset(out, 0, sizeof(*out));
    out->armed = (uint32_t)m->armed;
    out->src_la_mask = m->mask;
    out->avr_profile_mask = m->profile_mask;
    out->avr_dead = m->avr_dead;
    out->avr_announce_seq = m->announce_seq;
}

static int m_hpd_kick(void *ctx, int port)
{
    mock_ctx_t *m = (mock_ctx_t *)ctx;
    (void)port;
    m->hpd_kicks++;
    record_ev(m, EV_HPD_KICK);
    return m->hpd_rc;
}

static void m_sleep(void *ctx, int ms)
{
    (void)ctx;
    (void)ms;
}

static const supervisor_ops_t g_mock_ops = {
    .configure          = m_configure,
    .reset_avr_profile  = m_reset_hard,
    .invalidate_dynamic = m_invalidate_dyn,
    .probe_avr          = m_probe,
    .nudge_avr          = m_nudge,
    .poll_la            = m_poll,
    .get_stats          = m_stats,
    .hpd_kick           = m_hpd_kick,
    .sleep_ms           = m_sleep,
};

static void init_cfg(shield_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->auto_hpd_recover = 1;
}

static route_state_t make_active_route(void)
{
    route_state_t rt;
    memset(&rt, 0, sizeof(rt));
    rt.armed = 1;
    rt.tv_active = 1;
    rt.sound_arc = 1;
    rt.avr_found = 1;
    rt.arc_port = 3;
    rt.arc_port_plugged = 1;
    rt.plugged_port_mask = (1u << 2) | (1u << 3) | (1u << 4);
    rt.src_la_mask = (1u << 4);
    rt.src_la_port[4] = 2;
    rt.avr_pa = 0x3000;
    rt.active_la = 4;
    rt.active_port = 2;
    snprintf(rt.avr_port, sizeof(rt.avr_port), "HDMI_3");
    snprintf(rt.avr_name, sizeof(rt.avr_name), "C700");
    snprintf(rt.summary, sizeof(rt.summary), "ACTIVE input=HDMI_2 avr=C700@HDMI_3");
    return rt;
}

/* 1. Exact replay of 10:57:10 EIM SIMPLINK rescan: zero downtime, zero profile reset */
static void test_eim_rescan_hold_zero_downtime(void)
{
    shield_config_t cfg;
    init_cfg(&cfg);
    mock_ctx_t m = { .probe_dyn_adds = 0x30u, .probe_missing_adds = 0x0Fu, .poll_rc = 0 };
    route_supervisor_t sup;
    supervisor_init(&sup, &g_mock_ops, &m);
    volatile int stop = 0;

    route_state_t rt = make_active_route();
    supervisor_step(&sup, &cfg, 100, &rt, &stop);
    assert(sup.state == SUP_ARMED);
    assert(m.armed == 1 && m.mask == (1u << 4));
    assert(m.profile_mask == 0x3Fu);

    int probes_before = m.dyn_probes + m.missing_probes + m.full_probes;

    /* EIM drops LA-5 during rescan (no_avr_la5), cables remain plugged */
    route_state_t rt_no_avr = rt;
    rt_no_avr.armed = 0;
    rt_no_avr.avr_found = 0;
    rt_no_avr.avr_pa = 0;
    rt_no_avr.src_la_mask = 0;
    memset(rt_no_avr.src_la_port, 0, sizeof(rt_no_avr.src_la_port));
    snprintf(rt_no_avr.summary, sizeof(rt_no_avr.summary), "no_avr_la5 arcDevice=false input=HDMI_2");

    supervisor_step(&sup, &cfg, 110, &rt_no_avr, &stop);
    assert(sup.state == SUP_RESCAN_HOLD);
    assert(m.armed == 1 && m.mask == (1u << 4) && m.pa == 0x3000);
    assert(m.hard_resets == 0 && m.soft_invalidates == 0);
    assert(supervisor_next_poll_ms(&sup, 110) == SUP_FAST_POLL_MS);

    /* 4s later still no_avr_la5: HPD check polls LA-5, AVR replies alive -> no kick, stays armed */
    supervisor_step(&sup, &cfg, 114, &rt_no_avr, &stop);
    assert(sup.state == SUP_RESCAN_HOLD);
    assert(m.armed == 1 && m.poll_calls == 1 && m.hpd_kicks == 0);

    /* EIM finds C700 again but HDMI_2 still scanning (no_simplink_sources) */
    route_state_t rt_no_src = rt;
    rt_no_src.armed = 0;
    rt_no_src.src_la_mask = 0;
    memset(rt_no_src.src_la_port, 0, sizeof(rt_no_src.src_la_port));
    snprintf(rt_no_src.summary, sizeof(rt_no_src.summary), "no_simplink_sources input=HDMI_2 avr=C700@HDMI_3");

    supervisor_step(&sup, &cfg, 115, &rt_no_src, &stop);
    assert(sup.state == SUP_RESCAN_HOLD);
    assert(m.armed == 1 && m.mask == (1u << 4));

    /* EIM finishes rescan at +13s -> returns smoothly to SUP_ARMED with ZERO re-probing */
    supervisor_step(&sup, &cfg, 123, &rt, &stop);
    assert(sup.state == SUP_ARMED);
    assert(m.armed == 1 && m.mask == (1u << 4));
    assert(m.hard_resets == 0 && m.soft_invalidates == 0);
    assert(m.dyn_probes + m.missing_probes + m.full_probes == probes_before);
    assert(supervisor_next_poll_ms(&sup, 123) == SUP_STEADY_POLL_MS);
}

/* 2. Cold boot ordering: dynamic probe -> immediate nudge -> static fill */
static void test_cold_start_nudges_before_static_probe(void)
{
    shield_config_t cfg;
    init_cfg(&cfg);
    mock_ctx_t m = { .probe_dyn_adds = 0x30u, .probe_missing_adds = 0x0Fu };
    route_supervisor_t sup;
    supervisor_init(&sup, &g_mock_ops, &m);
    volatile int stop = 0;

    route_state_t rt = make_active_route();
    supervisor_step(&sup, &cfg, 10, &rt, &stop);

    int idx_dyn = -1, idx_nudge = -1, idx_static = -1;
    for (int i = 0; i < m.event_cnt; i++) {
        if (m.events[i] == EV_PROBE_DYN && idx_dyn < 0) idx_dyn = i;
        if (m.events[i] == EV_NUDGE && idx_nudge < 0) idx_nudge = i;
        if (m.events[i] == EV_PROBE_MISSING && idx_static < 0) idx_static = i;
    }
    assert(idx_dyn >= 0 && idx_nudge > idx_dyn && idx_static > idx_nudge);
}

/* 3. Suspend -> tv_speaker -> Active: keeps static AVR profile, fast-polls, skips static probe */
static void test_suspend_wake_preserves_static_profile(void)
{
    shield_config_t cfg;
    init_cfg(&cfg);
    mock_ctx_t m = { .probe_dyn_adds = 0x30u, .probe_missing_adds = 0x0Fu };
    route_supervisor_t sup;
    supervisor_init(&sup, &g_mock_ops, &m);
    volatile int stop = 0;

    route_state_t rt = make_active_route();
    supervisor_step(&sup, &cfg, 10, &rt, &stop);
    assert(m.profile_mask == 0x3Fu);

    /* TV suspends */
    route_state_t rt_susp;
    memset(&rt_susp, 0, sizeof(rt_susp));
    snprintf(rt_susp.summary, sizeof(rt_susp.summary), "power=Suspend");
    supervisor_step(&sup, &cfg, 20, &rt_susp, &stop);
    assert(sup.state == SUP_IDLE && m.armed == 0);
    assert(m.soft_invalidates == 1 && m.hard_resets == 0);
    assert((m.profile_mask & 0x0Fu) == 0x0Fu);
    assert(supervisor_next_poll_ms(&sup, 20) == SUP_STEADY_POLL_MS);

    /* TV wakes up, soundOutput briefly tv_speaker while eARC boots */
    route_state_t rt_spk;
    memset(&rt_spk, 0, sizeof(rt_spk));
    rt_spk.tv_active = 1;
    snprintf(rt_spk.summary, sizeof(rt_spk.summary), "soundOutput=tv_speaker");
    supervisor_step(&sup, &cfg, 100, &rt_spk, &stop);
    assert(sup.state == SUP_WAKING && m.armed == 0);
    assert(supervisor_next_poll_ms(&sup, 100) == SUP_FAST_POLL_MS);

    /* eARC comes up -> fast dynamic probe ONLY, immediate nudge, NO static probe */
    int missing_before = m.missing_probes;
    int nudges_before = m.nudge_calls;
    supervisor_step(&sup, &cfg, 102, &rt, &stop);
    assert(sup.state == SUP_ARMED && m.armed == 1);
    assert(m.missing_probes == missing_before);
    assert(m.nudge_calls == nudges_before + 1);
    assert(m.profile_mask == 0x3Fu);
}

/* 4. Physical unplug disarms immediately (no false rescan-hold) and filters unplugged sources */
static void test_physical_unplug_disarms_immediately(void)
{
    shield_config_t cfg;
    init_cfg(&cfg);
    mock_ctx_t m = { .probe_dyn_adds = 0x30u, .probe_missing_adds = 0x0Fu };
    route_supervisor_t sup;
    supervisor_init(&sup, &g_mock_ops, &m);
    volatile int stop = 0;

    /* Two sources: Apple TV LA 4 on HDMI_2, Xbox LA 8 on HDMI_4 */
    route_state_t rt = make_active_route();
    rt.src_la_mask = (1u << 4) | (1u << 8);
    rt.src_la_port[8] = 4;
    supervisor_step(&sup, &cfg, 10, &rt, &stop);
    assert(m.mask == ((1u << 4) | (1u << 8)));

    /* EIM rescans while HDMI_2 was physically unplugged -> only LA 8 held */
    route_state_t rt_unplug_atv = rt;
    rt_unplug_atv.armed = 0;
    rt_unplug_atv.src_la_mask = 0;
    memset(rt_unplug_atv.src_la_port, 0, sizeof(rt_unplug_atv.src_la_port));
    rt_unplug_atv.plugged_port_mask = (1u << 3) | (1u << 4);
    supervisor_step(&sup, &cfg, 15, &rt_unplug_atv, &stop);
    assert(sup.state == SUP_RESCAN_HOLD);
    assert(m.armed == 1 && m.mask == (1u << 8));

    /* ARC cable unplugged -> immediate disarm & hard profile reset */
    route_state_t rt_unplug_arc = rt_unplug_atv;
    rt_unplug_arc.avr_found = 0;
    rt_unplug_arc.arc_port_plugged = 0;
    rt_unplug_arc.plugged_port_mask = (1u << 4);
    supervisor_step(&sup, &cfg, 16, &rt_unplug_arc, &stop);
    assert(sup.state == SUP_IDLE && m.armed == 0);
    assert(m.hard_resets == 1 && m.profile_mask == 0);
}

/* 5. AVR swap triggers hard reset and full re-learn */
static void test_avr_swap_hard_resets(void)
{
    shield_config_t cfg;
    init_cfg(&cfg);
    mock_ctx_t m = { .probe_dyn_adds = 0x30u, .probe_missing_adds = 0x0Fu };
    route_supervisor_t sup;
    supervisor_init(&sup, &g_mock_ops, &m);
    volatile int stop = 0;

    route_state_t rt = make_active_route();
    supervisor_step(&sup, &cfg, 10, &rt, &stop);
    int missing_before = m.missing_probes;

    snprintf(rt.avr_name, sizeof(rt.avr_name), "Denon AVR");
    supervisor_step(&sup, &cfg, 15, &rt, &stop);
    assert(m.hard_resets == 1);
    assert(m.missing_probes == missing_before + 1);
}

/* 6. Dead AVR during rescan-hold still triggers ARC HPD recovery after 4s + 2 NACKs */
static void test_rescan_hold_hpd_recovery_when_avr_dead(void)
{
    shield_config_t cfg;
    init_cfg(&cfg);
    mock_ctx_t m = { .probe_dyn_adds = 0x30u, .probe_missing_adds = 0x0Fu, .poll_rc = -7 };
    route_supervisor_t sup;
    supervisor_init(&sup, &g_mock_ops, &m);
    volatile int stop = 0;

    route_state_t rt = make_active_route();
    supervisor_step(&sup, &cfg, 10, &rt, &stop);

    route_state_t rt_no_avr = rt;
    rt_no_avr.armed = 0;
    rt_no_avr.avr_found = 0;
    rt_no_avr.avr_pa = 0;
    rt_no_avr.src_la_mask = 0;
    memset(rt_no_avr.src_la_port, 0, sizeof(rt_no_avr.src_la_port));

    supervisor_step(&sup, &cfg, 20, &rt_no_avr, &stop);
    assert(sup.state == SUP_RESCAN_HOLD && m.hpd_kicks == 0);

    supervisor_step(&sup, &cfg, 24, &rt_no_avr, &stop);
    assert(m.hpd_kicks == 1);
    assert(m.poll_calls == 2);
    assert(m.armed == 0 && sup.state == SUP_WAKING);
    assert(m.hard_resets == 1);
}

/* 7. Rescan-hold expires cleanly after SUP_RESCAN_HOLD_MAX_S (20s) */
static void test_rescan_hold_expires_after_timeout(void)
{
    shield_config_t cfg;
    init_cfg(&cfg);
    mock_ctx_t m = { .probe_dyn_adds = 0x30u, .probe_missing_adds = 0x0Fu };
    route_supervisor_t sup;
    supervisor_init(&sup, &g_mock_ops, &m);
    volatile int stop = 0;

    route_state_t rt = make_active_route();
    supervisor_step(&sup, &cfg, 10, &rt, &stop);

    route_state_t rt_no_src = rt;
    rt_no_src.armed = 0;
    rt_no_src.src_la_mask = 0;
    memset(rt_no_src.src_la_port, 0, sizeof(rt_no_src.src_la_port));

    supervisor_step(&sup, &cfg, 20, &rt_no_src, &stop);
    assert(sup.state == SUP_RESCAN_HOLD && m.armed == 1);

    supervisor_step(&sup, &cfg, 39, &rt_no_src, &stop);
    assert(sup.state == SUP_RESCAN_HOLD && m.armed == 1);

    supervisor_step(&sup, &cfg, 40, &rt_no_src, &stop);
    assert(sup.state == SUP_WAKING && m.armed == 0 && m.hard_resets == 1);
}

/* 8. AVR reconnect announce (5f:84) refreshes only dynamic state + nudge, no static probe storm */
static void test_avr_announce_fast_refresh_only(void)
{
    shield_config_t cfg;
    init_cfg(&cfg);
    mock_ctx_t m = { .probe_dyn_adds = 0x30u, .probe_missing_adds = 0x0Fu };
    route_supervisor_t sup;
    supervisor_init(&sup, &g_mock_ops, &m);
    volatile int stop = 0;

    route_state_t rt = make_active_route();
    supervisor_step(&sup, &cfg, 10, &rt, &stop);
    int dyn_before = m.dyn_probes;
    int missing_before = m.missing_probes;
    int nudges_before = m.nudge_calls;

    m.announce_seq = 1;
    supervisor_step(&sup, &cfg, 12, &rt, &stop);
    assert(m.dyn_probes == dyn_before + 1);
    assert(m.missing_probes == missing_before);
    assert(m.nudge_calls == nudges_before + 1);
}

/* 9. Wake with lastUniqueId hint arms early while EIM still populates HDMI_2 subList */
static void test_wake_with_last_unique_id_hint(void)
{
    shield_config_t cfg;
    init_cfg(&cfg);
    mock_ctx_t m = { .probe_dyn_adds = 0x30u, .probe_missing_adds = 0x0Fu };
    route_supervisor_t sup;
    supervisor_init(&sup, &g_mock_ops, &m);
    volatile int stop = 0;

    route_state_t rt = make_active_route();
    rt.armed = 0;
    rt.src_la_mask = 0;
    memset(rt.src_la_port, 0, sizeof(rt.src_la_port));
    rt.hint_la_mask = (1u << 4);
    rt.hint_la_port[4] = 2;

    supervisor_step(&sup, &cfg, 10, &rt, &stop);
    assert(sup.state == SUP_RESCAN_HOLD);
    assert(m.armed == 1 && m.mask == (1u << 4));
    assert(m.nudge_calls == 1);
}

/* 10. Nudge retries transient failures up to cap and succeeds when source wakes */
static void test_nudge_retries_transient_failure(void)
{
    shield_config_t cfg;
    init_cfg(&cfg);
    mock_ctx_t m = { .probe_dyn_adds = 0x30u, .probe_missing_adds = 0x0Fu, .nudge_rc = -7 };
    route_supervisor_t sup;
    supervisor_init(&sup, &g_mock_ops, &m);
    volatile int stop = 0;

    route_state_t rt = make_active_route();
    supervisor_step(&sup, &cfg, 10, &rt, &stop);
    /* First tick tries once and fails; does NOT burn retry cap in the same tick */
    assert(m.nudge_calls == 1);
    assert((sup.nudged_mask & (1u << 4)) == 0);

    /* Next tick retries once more -> reaches cap (2) */
    supervisor_step(&sup, &cfg, 11, &rt, &stop);
    assert(m.nudge_calls == 2);
    assert((sup.nudged_mask & (1u << 4)) == 0);

    /* Subsequent tick stays capped (doesn't spam sleeping device) */
    supervisor_step(&sup, &cfg, 12, &rt, &stop);
    assert(m.nudge_calls == 2);

    /* When AVR announces wake, fail counters reset and nudge succeeds */
    m.nudge_rc = 0;
    m.announce_seq = 1;
    supervisor_step(&sup, &cfg, 14, &rt, &stop);
    assert(m.nudge_calls == 3);
    assert((sup.nudged_mask & (1u << 4)) != 0);
}

static route_state_t make_suspend_route(void)
{
    route_state_t rt;
    memset(&rt, 0, sizeof(rt));
    rt.active_la = -1;
    snprintf(rt.summary, sizeof(rt.summary), "power=Suspend");
    return rt;
}

/* Matches webos_inspect_route() early return on soundOutput=tv_speaker (arc_port_plugged=0) */
static route_state_t make_tv_speaker_route(void)
{
    route_state_t rt;
    memset(&rt, 0, sizeof(rt));
    rt.tv_active = 1;
    rt.active_la = -1;
    snprintf(rt.summary, sizeof(rt.summary), "soundOutput=tv_speaker");
    return rt;
}

/* 11. HPD kick's transient tv_speaker blip MUST NOT reset hpd_attempts into an infinite loop */
static void test_hpd_recovery_no_infinite_loop_across_tv_speaker_blip(void)
{
    shield_config_t cfg;
    init_cfg(&cfg);
    mock_ctx_t m = { .probe_dyn_adds = 0, .probe_missing_adds = 0, .poll_rc = -7 };
    route_supervisor_t sup;
    supervisor_init(&sup, &g_mock_ops, &m);
    volatile int stop = 0;

    route_state_t rt_no_avr = make_active_route();
    rt_no_avr.armed = 0;
    rt_no_avr.avr_found = 0;
    rt_no_avr.avr_pa = 0;
    rt_no_avr.src_la_mask = 0;
    memset(rt_no_avr.src_la_port, 0, sizeof(rt_no_avr.src_la_port));

    route_state_t rt_tv_spk = make_tv_speaker_route();

    /* Attempt #1 triggers after 4s of no_avr_la5 + NACK */
    supervisor_step(&sup, &cfg, 100, &rt_no_avr, &stop);
    supervisor_step(&sup, &cfg, 104, &rt_no_avr, &stop);
    assert(m.hpd_kicks == 1 && sup.hpd_attempts == 1);

    /* Our own HPD kick causes webOS to report tv_speaker for 3s, then back to external_arc + no_avr_la5 */
    supervisor_step(&sup, &cfg, 105, &rt_tv_spk, &stop);
    supervisor_step(&sup, &cfg, 107, &rt_tv_spk, &stop);
    assert(sup.hpd_attempts == 1); /* MUST NOT reset! */

    /* Still silent after 30s cooldown -> attempt #2 triggers */
    supervisor_step(&sup, &cfg, 110, &rt_no_avr, &stop);
    assert(m.hpd_kicks == 1);
    supervisor_step(&sup, &cfg, 134, &rt_no_avr, &stop);
    assert(m.hpd_kicks == 2 && sup.hpd_attempts == 2);

    /* Transient tv_speaker blip after attempt #2 still must NOT reset */
    supervisor_step(&sup, &cfg, 135, &rt_tv_spk, &stop);
    supervisor_step(&sup, &cfg, 138, &rt_tv_spk, &stop);
    assert(sup.hpd_attempts == 2);

    /* Even 60s later, exhausted cap (2/2) MUST stop kicking */
    supervisor_step(&sup, &cfg, 145, &rt_no_avr, &stop);
    supervisor_step(&sup, &cfg, 200, &rt_no_avr, &stop);
    assert(m.hpd_kicks == 2 && sup.hpd_attempts == 2);

    /* Explicit sustained user switch to tv_speaker (>15s after kick) DOES reset attempts */
    supervisor_step(&sup, &cfg, 205, &rt_tv_spk, &stop);
    assert(sup.hpd_attempts == 0);
}

/* 12. Preserved static profile (0x0f) after wake must NOT mask dead dynamic CEC (SAM|VOL == 0) */
static void test_hpd_recovery_fast_trigger_with_preserved_static_profile(void)
{
    shield_config_t cfg;
    init_cfg(&cfg);
    mock_ctx_t m = { .probe_dyn_adds = 0x30u, .probe_missing_adds = 0x0Fu, .poll_rc = 0 };
    route_supervisor_t sup;
    supervisor_init(&sup, &g_mock_ops, &m);
    volatile int stop = 0;

    /* Boot & learn full 0x3f profile */
    route_state_t rt = make_active_route();
    supervisor_step(&sup, &cfg, 10, &rt, &stop);
    assert(m.profile_mask == 0x3Fu);

    /* Suspend preserves static 0x0f, clears dynamic 0x30 */
    route_state_t rt_susp = make_suspend_route();
    supervisor_step(&sup, &cfg, 20, &rt_susp, &stop);
    assert(m.profile_mask == 0x0Fu);

    /* Wake with dead AVR CEC: dynamic probes add 0, LA-5 polls NACK, EIM still caches C700 */
    m.probe_dyn_adds = 0;
    m.probe_missing_adds = 0;
    m.poll_rc = -7;

    supervisor_step(&sup, &cfg, 30, &rt, &stop);
    assert(m.profile_mask == 0x0Fu);
    assert(m.hpd_kicks == 0);

    /* After 2s debounce (NOT 25s!), HPD recovery must fire immediately */
    supervisor_step(&sup, &cfg, 32, &rt, &stop);
    assert(m.hpd_kicks == 1 && sup.hpd_attempts == 1);
    assert(m.poll_calls == 2);
}

int main(void)
{
    test_eim_rescan_hold_zero_downtime();
    test_cold_start_nudges_before_static_probe();
    test_suspend_wake_preserves_static_profile();
    test_physical_unplug_disarms_immediately();
    test_avr_swap_hard_resets();
    test_rescan_hold_hpd_recovery_when_avr_dead();
    test_rescan_hold_expires_after_timeout();
    test_avr_announce_fast_refresh_only();
    test_wake_with_last_unique_id_hint();
    test_nudge_retries_transient_failure();
    test_hpd_recovery_no_infinite_loop_across_tv_speaker_blip();
    test_hpd_recovery_fast_trigger_with_preserved_static_profile();
    printf("all 12 supervisor tests PASSED\n");
    return 0;
}
