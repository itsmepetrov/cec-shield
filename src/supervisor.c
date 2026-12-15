#define _POSIX_C_SOURCE 200809L

#include "cec_shield.h"

#include <stdio.h>
#include <string.h>

/* Core static identity bits expected on any CEC 1.4/2.0 AVR: PA(0x01)|VID(0x02)|VER(0x04) */
#define STATIC_PROFILE_MASK  UINT32_C(0x07)
/* Live dynamic bits invalidated across suspend: SAM(0x10)|VOL(0x20) */
#define DYNAMIC_PROFILE_MASK UINT32_C(0x30)
/* Ideal operational profile: PA|VID|VER|SAM(0x10)|VOL(0x20) */
#define IDEAL_PROFILE_MASK   UINT32_C(0x37)

#define FAST_POLL_WINDOW_S   UINT64_C(8)
#define HPD_BLIP_GRACE_S     UINT64_C(15)
#define NUDGE_MAX_FAILS      2u

static const uint64_t g_reprobe_delays[3] = { 2, 6, 15 };

static int is_generic_avr_name(const char *s)
{
    return !s || !s[0] || strcmp(s, "AVR") == 0;
}

static void clear_cached_topology(route_supervisor_t *sup)
{
    sup->avr_port[0] = '\0';
    sup->avr_name[0] = '\0';
    sup->avr_pa = 0;
    sup->cached_src_mask = 0;
    memset(sup->cached_src_port, 0, sizeof(sup->cached_src_port));
    sup->cached_active_la = -1;
}

static int detect_avr_swap(const route_supervisor_t *sup, const route_state_t *rt)
{
    if (!rt->avr_found || !sup->avr_port[0])
        return 0;

    if (rt->avr_port[0] && strcmp(rt->avr_port, sup->avr_port) != 0)
        return 1;
    if (rt->avr_pa != 0 && sup->avr_pa != 0 && rt->avr_pa != sup->avr_pa)
        return 1;
    if (!is_generic_avr_name(rt->avr_name) &&
        !is_generic_avr_name(sup->avr_name) &&
        strcmp(rt->avr_name, sup->avr_name) != 0)
        return 1;
    return 0;
}

static void update_avr_identity(route_supervisor_t *sup, const route_state_t *rt)
{
    if (!rt->avr_found)
        return;
    if (rt->avr_port[0])
        snprintf(sup->avr_port, sizeof(sup->avr_port), "%s", rt->avr_port);
    if (!is_generic_avr_name(rt->avr_name) || !sup->avr_name[0])
        snprintf(sup->avr_name, sizeof(sup->avr_name), "%s", rt->avr_name);
    if (rt->avr_pa != 0)
        sup->avr_pa = rt->avr_pa;
}

static uint32_t filter_plugged_sources(uint32_t mask, const uint8_t la_port[16],
                                       const shield_config_t *cfg, const route_state_t *rt)
{
    uint32_t out = 0;
    for (int la = 1; la <= 14; la++) {
        if (la == 5 || !((mask >> la) & 1u))
            continue;
        uint8_t port = la_port[la];
        if (port < 1 || port > 4)
            continue;
        if (!((rt->plugged_port_mask >> port) & 1u))
            continue;
        if (cfg->only_active_input && rt->active_port != (int)port)
            continue;
        out |= (1u << la);
    }
    return out;
}

static void nudge_sources(route_supervisor_t *sup, uint32_t src_mask, int active_la,
                          volatile int *stop_flag)
{
    uint32_t todo = src_mask & (~sup->nudged_mask);
    if (!todo)
        return;

    int order[16];
    int ocnt = 0;
    if (active_la >= 1 && active_la <= 14 && active_la != 5 && ((todo >> active_la) & 1u))
        order[ocnt++] = active_la;
    for (int la = 1; la <= 14; la++) {
        if (la != 5 && la != active_la && ((todo >> la) & 1u))
            order[ocnt++] = la;
    }

    for (int i = 0; i < ocnt && (!stop_flag || !*stop_flag); i++) {
        int la = order[i];
        if (sup->nudge_fail_cnt[la] >= NUDGE_MAX_FAILS)
            continue;
        int nrc = sup->ops->nudge_avr(sup->ops_ctx, la);
        shield_log("nudge 5%x:7e:01+7a rc=%d", la, nrc);
        if (nrc == 0) {
            sup->nudged_mask |= (1u << la);
            sup->nudge_fail_cnt[la] = 0;
        } else {
            sup->nudge_fail_cnt[la]++;
        }
        if (i + 1 < ocnt && sup->ops->sleep_ms)
            sup->ops->sleep_ms(sup->ops_ctx, 40);
    }
}

static int maybe_recover_arc_hpd(route_supervisor_t *sup, const shield_config_t *cfg,
                                 uint64_t now_s, const route_state_t *rt,
                                 const shield_stats_t *st_now, int eff_armed)
{
    if (!rt->tv_active) {
        sup->unresponsive_since_s = 0;
        sup->hpd_attempts = 0;
        return 0;
    }

    if (!rt->sound_arc) {
        sup->unresponsive_since_s = 0;
        /*
         * webos_inspect_route() returns early on soundOutput != external_arc (leaving
         * arc_port_plugged=0). Our own ARC HPD pulse briefly makes webOS fall back to
         * soundOutput=tv_speaker for ~2-5s while eARC renegotiates — ignore transient
         * !sound_arc blips within HPD_BLIP_GRACE_S so hpd_attempts isn't reset into an
         * infinite retry loop.
         */
        if (sup->last_hpd_kick_s == 0 || now_s >= sup->last_hpd_kick_s + HPD_BLIP_GRACE_S)
            sup->hpd_attempts = 0;
        return 0;
    }

    if (!rt->arc_port_plugged) {
        sup->unresponsive_since_s = 0;
        sup->hpd_attempts = 0;
        return 0;
    }

    /* Require a live dynamic response (SAM or VOL), not just static identity preserved across suspend */
    if (rt->avr_found && !st_now->avr_dead &&
        (st_now->avr_profile_mask & DYNAMIC_PROFILE_MASK) != 0u) {
        sup->unresponsive_since_s = 0;
        sup->hpd_attempts = 0;
        return 0;
    }

    if (!cfg->auto_hpd_recover || rt->arc_port < 1 || rt->arc_port > 4)
        return 0;

    int avr_unresp = (!rt->avr_found) ||
                     (eff_armed && st_now->avr_dead) ||
                     (rt->avr_found && eff_armed &&
                      (st_now->avr_profile_mask & DYNAMIC_PROFILE_MASK) == 0u);
    if (!avr_unresp) {
        sup->unresponsive_since_s = 0;
        return 0;
    }

    if (sup->unresponsive_since_s == 0)
        sup->unresponsive_since_s = now_s;

    /*
     * When EIM doesn't list LA-5 (no_avr_la5, including during rescan-hold), wait 4s
     * before probing LA-5 so normal SIMPLINK rescans don't cause unnecessary polls.
     * When EIM lists LA-5 but CEC is dead/silent (no SAM/VOL replies), check after 2s.
     */
    uint64_t wait_s = rt->avr_found ? 2ULL : 4ULL;
    if (sup->hpd_attempts >= 2 ||
        now_s < sup->unresponsive_since_s + wait_s ||
        (sup->last_hpd_kick_s != 0 && now_s < sup->last_hpd_kick_s + 30ULL)) {
        return 0;
    }

    int p1 = sup->ops->poll_la(sup->ops_ctx, 5);
    int p2 = p1;
    if (p1 != 0) {
        if (sup->ops->sleep_ms)
            sup->ops->sleep_ms(sup->ops_ctx, 150);
        p2 = sup->ops->poll_la(sup->ops_ctx, 5);
    }

    if (p1 == 0 || p2 == 0) {
        /* AVR answered CEC directly — do NOT kick HPD */
        sup->unresponsive_since_s = now_s;
        if (rt->avr_found && eff_armed &&
            (st_now->avr_profile_mask & DYNAMIC_PROFILE_MASK) == 0u) {
            int pmask = sup->ops->probe_avr(sup->ops_ctx, PROBE_DYNAMIC_ONLY);
            shield_log("la5 alive on HPD check -> dynamic probe mask=0x%x", pmask);
        }
        return 0;
    }

    sup->hpd_attempts++;
    sup->last_hpd_kick_s = now_s;
    sup->unresponsive_since_s = 0;
    int krc = sup->ops->hpd_kick(sup->ops_ctx, rt->arc_port);
    if (krc == 0)
        sup->total_hpd_kicks++;
    shield_log("ARC HPD recovery #%d/2: HDMI_%d plugged & LA-5 NACK -> hpd_pulse(3s) rc=%d",
               sup->hpd_attempts, rt->arc_port, krc);

    sup->ops->configure(sup->ops_ctx, 0, 0, 0);
    sup->ops->reset_avr_profile(sup->ops_ctx);
    clear_cached_topology(sup);
    sup->rescan_hold_since_s = 0;
    sup->rescan_hold_active = 0;
    sup->nudged_mask = 0;
    memset(sup->nudge_fail_cnt, 0, sizeof(sup->nudge_fail_cnt));
    sup->reprobe_idx = 0;
    sup->next_reprobe_at = 0;
    return 1;
}

void supervisor_init(route_supervisor_t *sup, const supervisor_ops_t *ops, void *ops_ctx)
{
    memset(sup, 0, sizeof(*sup));
    sup->state = SUP_IDLE;
    sup->cached_active_la = -1;
    sup->ops = ops;
    sup->ops_ctx = ops_ctx;
}

void supervisor_step(route_supervisor_t *sup, const shield_config_t *cfg,
                     uint64_t now_s, const route_state_t *rt, volatile int *stop_flag)
{
    shield_stats_t st_now;
    memset(&st_now, 0, sizeof(st_now));
    sup->ops->get_stats(sup->ops_ctx, &st_now);

    if (!sup->prev_tv_active && rt->tv_active)
        sup->fast_poll_until_s = now_s + FAST_POLL_WINDOW_S;

    int eff_armed = 0;
    uint32_t eff_mask = 0;
    uint16_t eff_pa = 0;
    int eff_active_la = -1;
    int avr_swapped = 0;
    int holding = 0;

    if (rt->armed && rt->src_la_mask != 0) {
        /* Case 1: Live EIM route has both AVR LA-5 and >=1 SIMPLINK source */
        avr_swapped = detect_avr_swap(sup, rt);
        if (avr_swapped) {
            sup->ops->reset_avr_profile(sup->ops_ctx);
            sup->nudged_mask = 0;
            memset(sup->nudge_fail_cnt, 0, sizeof(sup->nudge_fail_cnt));
            sup->reprobe_idx = 0;
            sup->next_reprobe_at = 0;
        }

        /* Reset nudge retry counters for any LA freshly appearing in live EIM */
        uint32_t newly_live = rt->src_la_mask & (~sup->cached_src_mask);
        for (int la = 1; la <= 14; la++) {
            if ((newly_live >> la) & 1u)
                sup->nudge_fail_cnt[la] = 0;
        }

        update_avr_identity(sup, rt);
        sup->cached_src_mask = rt->src_la_mask;
        memcpy(sup->cached_src_port, rt->src_la_port, sizeof(sup->cached_src_port));
        sup->cached_active_la = rt->active_la;
        sup->rescan_hold_since_s = 0;
        sup->rescan_hold_active = 0;

        eff_armed = 1;
        eff_mask = rt->src_la_mask;
        eff_pa = rt->avr_pa ? rt->avr_pa : sup->avr_pa;
        eff_active_la = rt->active_la;
        sup->state = SUP_ARMED;
    } else if (rt->tv_active && rt->sound_arc && rt->arc_port_plugged && !st_now.avr_dead) {
        /*
         * Case 2: TV is Active on external_arc with ARC cable physically plugged in,
         * but EIM temporarily omits LA-5 (no_avr_la5) or sources (no_simplink_sources)
         * during a SIMPLINK topology rescan.
         */
        if (rt->avr_found && detect_avr_swap(sup, rt)) {
            sup->ops->reset_avr_profile(sup->ops_ctx);
            clear_cached_topology(sup);
            sup->rescan_hold_since_s = 0;
            sup->rescan_hold_active = 0;
            sup->state = SUP_WAKING;
        } else {
            if (rt->avr_found)
                update_avr_identity(sup, rt);

            uint32_t cand_mask = 0;
            if (rt->src_la_mask != 0) {
                cand_mask = rt->src_la_mask;
                sup->cached_src_mask = rt->src_la_mask;
                memcpy(sup->cached_src_port, rt->src_la_port, sizeof(sup->cached_src_port));
                if (rt->active_la >= 1)
                    sup->cached_active_la = rt->active_la;
            } else {
                cand_mask = filter_plugged_sources(sup->cached_src_mask, sup->cached_src_port, cfg, rt);
                if (cand_mask == 0 && rt->avr_found && rt->hint_la_mask != 0)
                    cand_mask = filter_plugged_sources(rt->hint_la_mask, rt->hint_la_port, cfg, rt);
            }

            uint16_t cand_pa = rt->avr_pa ? rt->avr_pa : sup->avr_pa;
            int can_hold = (cand_mask != 0 && cand_pa != 0) &&
                           (sup->was_armed || rt->avr_found);

            if (can_hold) {
                if (!sup->rescan_hold_active) {
                    sup->rescan_hold_since_s = now_s;
                    sup->rescan_hold_active = 1;
                }
                if (now_s < sup->rescan_hold_since_s + SUP_RESCAN_HOLD_MAX_S) {
                    holding = 1;
                    eff_armed = 1;
                    eff_mask = cand_mask;
                    eff_pa = cand_pa;
                    eff_active_la = (rt->active_la >= 1) ? rt->active_la : sup->cached_active_la;
                    sup->state = SUP_RESCAN_HOLD;
                } else {
                    /* Rescan hold expired without EIM recovery -> hard reset & disarm */
                    shield_log("rescan hold expired (%llus) -> disarming and resetting profile",
                               (unsigned long long)(now_s - sup->rescan_hold_since_s));
                    sup->ops->reset_avr_profile(sup->ops_ctx);
                    clear_cached_topology(sup);
                    sup->rescan_hold_since_s = 0;
                    sup->rescan_hold_active = 0;
                    sup->state = SUP_WAKING;
                }
            } else {
                if (sup->was_armed)
                    sup->ops->invalidate_dynamic(sup->ops_ctx);
                sup->rescan_hold_since_s = 0;
                sup->rescan_hold_active = 0;
                sup->state = SUP_WAKING;
            }
        }
    } else if (rt->tv_active && rt->sound_arc && !rt->arc_port_plugged) {
        /* Case 3: Physical ARC HDMI cable unplugged -> hard reset & clear topology */
        if (sup->was_armed || sup->avr_pa != 0)
            sup->ops->reset_avr_profile(sup->ops_ctx);
        clear_cached_topology(sup);
        sup->rescan_hold_since_s = 0;
        sup->rescan_hold_active = 0;
        sup->state = SUP_IDLE;
    } else if (!rt->tv_active || !rt->sound_arc) {
        /* Case 4: TV suspended or audio switched to tv_speaker/optical -> soft disarm, keep static AVR profile */
        if (sup->was_armed)
            sup->ops->invalidate_dynamic(sup->ops_ctx);
        sup->rescan_hold_since_s = 0;
        sup->rescan_hold_active = 0;
        sup->state = (rt->tv_active && now_s < sup->fast_poll_until_s) ? SUP_WAKING : SUP_IDLE;
    } else {
        /* Case 5: TV active on ARC + plugged, live EIM disarmed, and dead-AVR breaker tripped */
        sup->rescan_hold_since_s = 0;
        sup->rescan_hold_active = 0;
        sup->state = SUP_WAKING;
    }

    sup->ops->configure(sup->ops_ctx, eff_armed, eff_mask, eff_pa);

    char log_summary[sizeof(sup->prev_summary)];
    if (holding) {
        snprintf(log_summary, sizeof(log_summary), "%.280s [rescan-hold mask=0x%x]",
                 rt->summary, eff_mask);
    } else {
        snprintf(log_summary, sizeof(log_summary), "%.319s", rt->summary);
    }
    if (strcmp(log_summary, sup->prev_summary) != 0) {
        shield_log("route: %s (armed=%s)", log_summary, eff_armed ? "true" : "false");
        memcpy(sup->prev_summary, log_summary, sizeof(sup->prev_summary));
    }

    sup->ops->get_stats(sup->ops_ctx, &st_now);

    if (eff_armed && eff_mask != 0) {
        int newly_armed = (!sup->was_armed) || avr_swapped;
        int avr_announced = (!newly_armed && st_now.avr_announce_seq != sup->prev_announce_seq);
        int nudged_this_step = 0;
        sup->prev_announce_seq = st_now.avr_announce_seq;

        if (newly_armed || avr_announced) {
            if (avr_announced) {
                shield_log("avr reconnect/announce detected (seq=%u) -> fast refresh",
                           st_now.avr_announce_seq);
            }

            /* 1. Fast dynamic probe (SAM + live volume only, ~150-250ms) */
            int pmask = sup->ops->probe_avr(sup->ops_ctx, PROBE_DYNAMIC_ONLY);
            sup->ops->get_stats(sup->ops_ctx, &st_now);
            sup->prev_announce_seq = st_now.avr_announce_seq;
            sup->nudged_mask = 0;
            memset(sup->nudge_fail_cnt, 0, sizeof(sup->nudge_fail_cnt));
            shield_log("%s probe mask=0x%x", avr_announced ? "announce" : "armed", pmask);

            /* 2. Immediate nudge so Apple TV/sources re-lock onto LA-5 before any static queries */
            if (!st_now.avr_dead) {
                nudge_sources(sup, eff_mask, eff_active_la, stop_flag);
                nudged_this_step = 1;
            }

            /* 3. Fill static AVR identity (PA/VID/VER/FEAT) ONLY if still missing */
            if ((!stop_flag || !*stop_flag) &&
                (pmask < 0 || (((uint32_t)pmask) & STATIC_PROFILE_MASK) != STATIC_PROFILE_MASK)) {
                pmask = sup->ops->probe_avr(sup->ops_ctx, PROBE_MISSING);
                sup->ops->get_stats(sup->ops_ctx, &st_now);
                sup->prev_announce_seq = st_now.avr_announce_seq;
                shield_log("static probe mask=0x%x", pmask);
            }

            if (pmask < 0 || (((uint32_t)pmask) & IDEAL_PROFILE_MASK) != IDEAL_PROFILE_MASK) {
                sup->reprobe_idx = 0;
                sup->next_reprobe_at = now_s + g_reprobe_delays[0];
            } else {
                sup->next_reprobe_at = 0;
            }
        } else if (sup->next_reprobe_at && now_s >= sup->next_reprobe_at) {
            if ((st_now.avr_profile_mask & IDEAL_PROFILE_MASK) == IDEAL_PROFILE_MASK) {
                sup->next_reprobe_at = 0;
            } else {
                int pmask = sup->ops->probe_avr(sup->ops_ctx, PROBE_MISSING);
                sup->ops->get_stats(sup->ops_ctx, &st_now);
                shield_log("deferred reprobe #%d mask=0x%x", sup->reprobe_idx + 1, pmask);
                if (pmask >= 0 && (((uint32_t)pmask) & IDEAL_PROFILE_MASK) == IDEAL_PROFILE_MASK) {
                    sup->next_reprobe_at = 0;
                    sup->nudged_mask = 0;
                    memset(sup->nudge_fail_cnt, 0, sizeof(sup->nudge_fail_cnt));
                } else {
                    sup->reprobe_idx++;
                    if (sup->reprobe_idx < 3)
                        sup->next_reprobe_at = now_s + g_reprobe_delays[sup->reprobe_idx];
                    else
                        sup->next_reprobe_at = 0;
                }
            }
        }

        if (!st_now.avr_dead && !nudged_this_step)
            nudge_sources(sup, eff_mask, eff_active_la, stop_flag);
    } else {
        sup->nudged_mask = 0;
        memset(sup->nudge_fail_cnt, 0, sizeof(sup->nudge_fail_cnt));
        sup->next_reprobe_at = 0;
        sup->prev_announce_seq = st_now.avr_announce_seq;
    }

    if (maybe_recover_arc_hpd(sup, cfg, now_s, rt, &st_now, eff_armed)) {
        eff_armed = 0;
        sup->state = SUP_WAKING;
        sup->fast_poll_until_s = now_s + FAST_POLL_WINDOW_S + 4ULL;
    }

    sup->was_armed = eff_armed;
    sup->prev_tv_active = rt->tv_active;
    sup->prev_arc_plugged = rt->arc_port_plugged;
}

int supervisor_next_poll_ms(const route_supervisor_t *sup, uint64_t now_s)
{
    if (sup->state == SUP_WAKING || sup->state == SUP_RESCAN_HOLD)
        return SUP_FAST_POLL_MS;
    if (sup->fast_poll_until_s && now_s < sup->fast_poll_until_s)
        return SUP_FAST_POLL_MS;
    return SUP_STEADY_POLL_MS;
}
