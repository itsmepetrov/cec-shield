/*
 * cec_engine.c — Realtek RTD Hardware HDMI-CEC ACK Shield, Decoder, LA-5 Responder & Replay Engine.
 *
 * 100% pure HDMI-CEC:
 *   - 3 cooperating RT wire workers (CPU 1, 2, 3; SCHED_FIFO prio 90; mlockall) with wait-free
 *     Bit-9 Rescue ACK (CEC_CR0.cec_mode=2) and 1500us atomic release watchdog.
 *   - Edge-triggered decoder supporting unicast & broadcast (inverted ACK) frames.
 *   - Multi-source bitmask (bits 1..14 excluding LA 5).
 *   - Dynamic AVR profile learning (0x83/8C/9F/A5/7D/71 + passive snooping).
 *   - Coalesced pure-CEC replay (05:44:<key> + 05:45), self-calibrating step size, HUD reconcile,
 *     deferred TV-0 safety net, dead-AVR circuit breaker (05:8f ping), and external backend condvar queue.
 */
#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "cec_shield.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

/* Realtek RTD CEC register word offsets from dynamic phys_base */
#define REG_CR0         0   /* +0x00 */
#define REG_RTCR0       1   /* +0x04 */
#define REG_RXCR0       2   /* +0x08 */
#define REG_TXCR0       3   /* +0x0C */
#define REG_TXDR0       4   /* +0x10 */
#define REG_TXDR1       5   /* +0x14 */
#define REG_TXDR2       6   /* +0x18 */

#define CR0_MODE_MASK   UINT32_C(0xC0000000)
#define CR0_MODE_NORMAL UINT32_C(0x40000000)
#define CR0_MODE_TEST   UINT32_C(0x80000000)
#define CR0_TEST_PAD_EN UINT32_C(0x10000000)
#define CR0_TEST_DATA   UINT32_C(0x0000001F)

#define TXCR0_ADDR_EN   UINT32_C(0x00100000)
#define TXCR0_EN        UINT32_C(0x00008000)
#define TXCR0_RST       UINT32_C(0x00004000)
#define TXCR0_EOM       UINT32_C(0x00000080)
#define TXCR0_INT       UINT32_C(0x00000040)

#define IOCTL_CEC_S_MODE        0x40046109UL
#define CEC_MODE_EXCL_INITIATOR 2u

#define NUM_RT_WORKERS    3
#define RING_SIZE         256
#define EXT_QUEUE_SIZE    32
#define MAX_PENDING_STEPS 6

struct wire_frame {
    uint64_t start_us;
    uint64_t end_us;
    uint8_t  len;
    uint8_t  self_tx;
    uint8_t  bytes[16];
    uint16_t ack_mask;
    uint16_t rescued_mask;
    uint16_t max_blip_us;
    uint16_t max_ack_us;
};

struct avr_profile {
    uint16_t pa;
    uint8_t  vendor_id[3];
    uint8_t  cec_version;
    uint8_t  features[8];
    uint8_t  features_len;
    uint8_t  sam_on;
    /* bit0=pa, bit1=vendor, bit2=ver, bit3=features, bit4=sam, bit5=vol */
    uint32_t valid_mask;
};

struct shared_decoder {
    int in_frame;
    int bit;
    int block;
    uint8_t cur_byte;
    int cur_eom;
    int target_match;

    int prev_lvl;
    int started_high;
    uint64_t fall_t;
    uint64_t rise_t;
    uint64_t prev_fall_t;

    struct wire_frame cur;
};

struct ext_event {
    uint8_t key;
    uint8_t from_tv0;
};

static volatile uint32_t *g_regs = NULL;
static void *g_map_page = NULL;
static size_t g_map_size = 0;

static volatile int      g_running = 0;
static volatile int      g_armed = 0;
static volatile uint32_t g_src_la_mask = 0;
static volatile int      g_use_ext_backend = 0;
static volatile int      g_tv0_mode = TV0_MODE_AUTO;

static pthread_mutex_t g_prof_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_tx_mu   = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_ext_mu  = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_ext_cv  = PTHREAD_COND_INITIALIZER;
static struct avr_profile g_avr;

/* External backend event queue + pure-CEC requeue fallback */
static struct ext_event  g_ext_q[EXT_QUEUE_SIZE];
static int               g_ext_head = 0;
static int               g_ext_tail = 0;
static volatile int      g_requeue_steps = 0;
static volatile int      g_requeue_mute  = 0;
static volatile uint64_t g_last_ext_push_us = 0;

/* Self-TX suppression markers */
static volatile int     g_self_tx_active = 0;
static volatile uint8_t g_self_tx_hdr = 0;
static volatile uint8_t g_self_tx_op  = 0;
static volatile int     g_queue_clear_req = 0;

/* Wait-free Bit-9 rescue trigger & release watchdog */
static volatile uint64_t g_ack_arm_fall_us = 0;
static volatile int      g_ack_rescued_flag = 0;
static volatile uint32_t g_ack_blip_us = 0;
static volatile uint64_t g_release_at_us = 0;
static volatile uint32_t g_cr0_restore = 0;
static volatile uint32_t g_rescue_seq = 0;

/* Edge-triggered decoder state */
static volatile uint32_t g_dec_lock = 0;
static volatile int      g_expected_lvl = 1;
static volatile int      g_wire_busy = 0;
static volatile uint64_t g_frame_timeout_us = 0;
static volatile uint64_t g_active_hb_us = 0;
static struct shared_decoder g_dec;

/* Lock-free ring buffer to control thread */
static struct wire_frame g_ring[RING_SIZE];
static volatile uint32_t g_ring_head = 0;
static volatile uint32_t g_ring_tail = 0;

/* Fast reply / activity timestamps */
static volatile uint64_t g_avr_reply_audio_us[16];
static volatile uint64_t g_avr_reply_sam_us[16];
static volatile uint64_t g_avr_reply_pwr_us[16];
static volatile uint64_t g_avr_reply_ver_us[16];
static volatile uint64_t g_avr_reply_pa_us = 0;
static volatile uint64_t g_avr_reply_vid_us = 0;
static volatile uint64_t g_avr_reply_feat_us = 0;
static volatile uint64_t g_avr_tx_hdr_us = 0;
static volatile uint64_t g_avr_tx_end_us = 0;
static volatile uint64_t g_src_tx_end_us = 0;
static volatile uint64_t g_last_native_key_us = 0;
static volatile uint64_t g_last_src5_key_us[16];
static volatile uint64_t g_last_tv_fwd_key_us = 0;

/* Live confirmed AVR volume & SAM state: bit7=mute, bits6..0=volume(0..100), 0xFF=unknown */
static volatile uint32_t g_vol_byte = 0xFF;
static volatile uint64_t g_vol_updated_us = 0;
static volatile uint64_t g_sam_updated_us = 0;

/* Per-LA known volume byte & Audio-Status capability tracking */
static volatile uint32_t g_src_known_vol[16];
static volatile uint32_t g_src_audio_cap_mask = 0;

/* Pure-CEC replay queue & predictive volume tracking */
static int      g_pending_steps = 0;
static int      g_pending_mute = 0;
static uint64_t g_pending_since_us = 0;
static uint64_t g_last_replay_try_us = 0;
static uint64_t g_last_replay_ok_us = 0;
static int      g_need_vol_reconcile = 0;
static uint32_t g_step_x10 = 10;
static uint8_t  g_cal_prev_vol = 0xFF;
static int      g_cal_key_count = 0;
static int      g_cal_dir = 0;

/* Deferred TV-0 fallback state */
static uint8_t  g_tv0_defer_key = 0;
static int      g_tv0_defer_src = -1;
static uint64_t g_tv0_defer_us  = 0;
static uint32_t g_tv0_defer_vol = 0xFF;

/* Dead-AVR circuit breaker & hot-plug announce tracking */
static volatile int      g_avr_dead = 0;
static volatile int      g_probing  = 0;
static volatile uint64_t g_last_pa_query_us = 0;
static int               g_consec_avr_nacks = 0;
static uint64_t          g_last_dead_poll_us = 0;

static shield_stats_t g_stats;
static pthread_t g_rt_threads[NUM_RT_WORKERS];
static int g_num_rt_workers = 0;
static pthread_t g_ctrl_thread;

static inline uint64_t mono_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000ULL + (uint64_t)(t.tv_nsec / 1000L);
}

static inline void check_release_pad(uint64_t now)
{
    uint64_t rel = __atomic_load_n(&g_release_at_us, __ATOMIC_ACQUIRE);
    if (rel && now >= rel) {
        if (__atomic_compare_exchange_n(&g_release_at_us, &rel, 0ULL, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            uint32_t orig = __atomic_load_n(&g_cr0_restore, __ATOMIC_RELAXED);
            if (orig) {
                g_regs[REG_CR0] = orig;
                __sync_synchronize();
            }
        }
    }
}

static void force_release_pad(void)
{
    uint64_t rel = __atomic_exchange_n(&g_release_at_us, 0ULL, __ATOMIC_ACQ_REL);
    if (rel) {
        uint32_t orig = __atomic_load_n(&g_cr0_restore, __ATOMIC_RELAXED);
        if (orig) {
            g_regs[REG_CR0] = orig;
            __sync_synchronize();
        }
    }
}

static inline int is_target_src(int init)
{
    if (init < 1 || init > 14 || init == 5)
        return 0;
    uint32_t mask = __atomic_load_n(&g_src_la_mask, __ATOMIC_RELAXED);
    return ((mask >> init) & 1u) != 0;
}

static inline void push_frame_locked(const struct wire_frame *f)
{
    if (f->len == 0)
        return;

    int init = (f->bytes[0] >> 4) & 0xF;
    int dest = f->bytes[0] & 0xF;
    int is_self = f->self_tx;

    if (is_target_src(init)) {
        __atomic_store_n(&g_src_tx_end_us, f->end_us, __ATOMIC_RELEASE);
        if (dest == 5 && f->len >= 3 && f->bytes[1] == 0x44 &&
            (f->bytes[2] == 0x41 || f->bytes[2] == 0x42 || f->bytes[2] == 0x43)) {
            __atomic_store_n(&g_last_src5_key_us[init], f->end_us, __ATOMIC_RELEASE);
        }
    }

    if (init == 0 && dest == 5 && !is_self && f->len >= 3 && f->bytes[1] == 0x44 &&
        (f->bytes[2] == 0x41 || f->bytes[2] == 0x42 || f->bytes[2] == 0x43)) {
        __atomic_store_n(&g_last_tv_fwd_key_us, f->end_us, __ATOMIC_RELEASE);
    }

    if (dest == 5 && f->len >= 2 && f->bytes[1] == 0x83) {
        __atomic_store_n(&g_last_pa_query_us, f->end_us, __ATOMIC_RELEASE);
    }

    if (init == 5 && !is_self) {
        __atomic_store_n(&g_avr_tx_end_us, f->end_us, __ATOMIC_RELEASE);
        if (__atomic_exchange_n(&g_avr_dead, 0, __ATOMIC_ACQ_REL)) {
            g_stats.avr_dead = 0;
            __atomic_fetch_add(&g_stats.avr_announce_seq, 1, __ATOMIC_RELEASE);
        }
        if (f->len >= 2) {
            uint8_t op = f->bytes[1];
            if (op == 0x7A && f->len >= 3 && (f->bytes[2] & 0x7F) <= 100) {
                __atomic_store_n(&g_vol_byte, (uint32_t)f->bytes[2], __ATOMIC_RELEASE);
                __atomic_store_n(&g_vol_updated_us, f->end_us, __ATOMIC_RELEASE);
                g_stats.last_vol_byte = f->bytes[2];
                if (dest >= 1 && dest <= 14 && dest != 5) {
                    __atomic_store_n(&g_avr_reply_audio_us[dest], f->end_us, __ATOMIC_RELEASE);
                    __atomic_store_n(&g_src_known_vol[dest], (uint32_t)f->bytes[2], __ATOMIC_RELEASE);
                }
            } else if (op == 0x7E && f->len >= 3 && dest >= 1 && dest <= 14 && dest != 5) {
                __atomic_store_n(&g_avr_reply_sam_us[dest], f->end_us, __ATOMIC_RELEASE);
            } else if (op == 0x72 && f->len >= 3 && f->bytes[2] == 1) {
                if (dest == 0xF) {
                    for (int la = 1; la <= 14; la++)
                        if (la != 5) __atomic_store_n(&g_avr_reply_sam_us[la], f->end_us, __ATOMIC_RELEASE);
                } else if (dest >= 1 && dest <= 14 && dest != 5) {
                    __atomic_store_n(&g_avr_reply_sam_us[dest], f->end_us, __ATOMIC_RELEASE);
                }
            } else if (op == 0x84 && dest == 0xF && f->len >= 5) {
                __atomic_store_n(&g_avr_reply_pa_us, f->end_us, __ATOMIC_RELEASE);
                uint64_t pq = __atomic_load_n(&g_last_pa_query_us, __ATOMIC_ACQUIRE);
                int solicited = (pq && f->end_us >= pq && (f->end_us - pq) < 500000ULL);
                if (!__atomic_load_n(&g_probing, __ATOMIC_ACQUIRE) && !solicited)
                    __atomic_fetch_add(&g_stats.avr_announce_seq, 1, __ATOMIC_RELEASE);
            } else if (op == 0x90 && dest >= 1 && dest <= 14 && dest != 5) {
                __atomic_store_n(&g_avr_reply_pwr_us[dest], f->end_us, __ATOMIC_RELEASE);
            } else if (op == 0x9E && f->len >= 3 && dest >= 1 && dest <= 14 && dest != 5) {
                __atomic_store_n(&g_avr_reply_ver_us[dest], f->end_us, __ATOMIC_RELEASE);
            } else if (op == 0x87 && dest == 0xF && f->len >= 5) {
                __atomic_store_n(&g_avr_reply_vid_us, f->end_us, __ATOMIC_RELEASE);
            } else if (op == 0xA6 && dest == 0xF && f->len >= 4) {
                __atomic_store_n(&g_avr_reply_feat_us, f->end_us, __ATOMIC_RELEASE);
            }
        }
    }

    g_stats.frames_total++;
    uint32_t h = __atomic_load_n(&g_ring_head, __ATOMIC_RELAXED);
    uint32_t t = __atomic_load_n(&g_ring_tail, __ATOMIC_ACQUIRE);
    uint32_t next = (h + 1u) & (RING_SIZE - 1u);
    if (next != t) {
        g_ring[h] = *f;
        __atomic_store_n(&g_ring_head, next, __ATOMIC_RELEASE);
    }
}

static inline void dec_reset(struct shared_decoder *d, uint64_t now, int lvl)
{
    d->in_frame = 0;
    d->bit = -1;
    d->prev_lvl = lvl;
    d->rise_t = now;
    d->fall_t = now;
    d->started_high = 0;
    __atomic_store_n(&g_ack_arm_fall_us, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_ack_rescued_flag, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_frame_timeout_us, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_expected_lvl, lvl, __ATOMIC_RELEASE);
    __atomic_store_n(&g_wire_busy, (lvl == 0) ? 1 : 0, __ATOMIC_RELEASE);
}

static inline void dec_event_locked(uint64_t now, int lvl)
{
    struct shared_decoder *d = &g_dec;

    /* 1. Active Bit-9 ACK watch completion */
    uint64_t arm = __atomic_load_n(&g_ack_arm_fall_us, __ATOMIC_ACQUIRE);
    if (arm) {
        uint64_t dt = (now >= arm) ? (now - arm) : 0ULL;
        int rescued = __atomic_load_n(&g_ack_rescued_flag, __ATOMIC_ACQUIRE);
        uint64_t rel = __atomic_load_n(&g_release_at_us, __ATOMIC_ACQUIRE);

        if (rescued) {
            if (rel == 0ULL && (lvl == 1 || dt > 1950ULL)) {
                uint16_t w = (uint16_t)dt;
                uint16_t blip = (uint16_t)__atomic_load_n(&g_ack_blip_us, __ATOMIC_RELAXED);
                if (w > d->cur.max_ack_us) d->cur.max_ack_us = w;
                if (blip > d->cur.max_blip_us) d->cur.max_blip_us = blip;
                if (d->block < 16) {
                    d->cur.ack_mask |= (uint16_t)(1u << d->block);
                    d->cur.rescued_mask |= (uint16_t)(1u << d->block);
                }
                if (d->cur.len < 16)
                    d->cur.bytes[d->cur.len++] = d->cur_byte;
                d->cur_byte = 0;
                d->rise_t = now;
                d->prev_lvl = lvl;
                __atomic_store_n(&g_ack_arm_fall_us, 0ULL, __ATOMIC_RELEASE);
                __atomic_store_n(&g_ack_rescued_flag, 0, __ATOMIC_RELEASE);
                __atomic_store_n(&g_expected_lvl, lvl, __ATOMIC_RELEASE);
                if (d->cur_eom) {
                    d->cur.end_us = now;
                    push_frame_locked(&d->cur);
                    d->in_frame = 0;
                    d->bit = -1;
                    __atomic_store_n(&g_frame_timeout_us, 0ULL, __ATOMIC_RELEASE);
                    __atomic_store_n(&g_wire_busy, 0, __ATOMIC_RELEASE);
                } else {
                    d->block++;
                    d->bit = 0;
                    __atomic_store_n(&g_frame_timeout_us, now + 4200ULL, __ATOMIC_RELEASE);
                }
            } else if (dt > 2200ULL) {
                force_release_pad();
                dec_reset(d, now, lvl);
            }
            return;
        }

        if (lvl == 1 && dt > 1040ULL) {
            uint16_t w = (uint16_t)dt;
            int acked = (w >= 1150 && w <= 2000);
            if (w > d->cur.max_ack_us) d->cur.max_ack_us = w;
            if (d->block < 16 && acked) d->cur.ack_mask |= (uint16_t)(1u << d->block);
            if (acked) g_stats.native_ack_bytes++;
            else       g_stats.nack_bytes++;

            if (d->cur.len < 16)
                d->cur.bytes[d->cur.len++] = d->cur_byte;
            d->cur_byte = 0;
            d->rise_t = now;
            d->prev_lvl = 1;
            __atomic_store_n(&g_ack_arm_fall_us, 0ULL, __ATOMIC_RELEASE);
            __atomic_store_n(&g_expected_lvl, 1, __ATOMIC_RELEASE);
            if (d->cur_eom || !acked) {
                d->cur.end_us = now;
                push_frame_locked(&d->cur);
                d->in_frame = 0;
                d->bit = -1;
                __atomic_store_n(&g_frame_timeout_us, 0ULL, __ATOMIC_RELEASE);
                __atomic_store_n(&g_wire_busy, 0, __ATOMIC_RELEASE);
            } else {
                d->block++;
                d->bit = 0;
                __atomic_store_n(&g_frame_timeout_us, now + 4200ULL, __ATOMIC_RELEASE);
            }
            return;
        }
        if (dt > 2200ULL) {
            dec_reset(d, now, lvl);
        }
        return;
    }

    /* 2. Frame idle timeout */
    uint64_t ft = __atomic_load_n(&g_frame_timeout_us, __ATOMIC_RELAXED);
    if (d->in_frame && lvl == d->prev_lvl) {
        if (ft && now >= ft) {
            d->cur.end_us = d->rise_t;
            if (d->cur.len > 0)
                push_frame_locked(&d->cur);
            dec_reset(d, now, lvl);
        }
        return;
    }

    if (lvl == d->prev_lvl)
        return;

    /* 3. Real edge transition */
    d->prev_lvl = lvl;
    __atomic_store_n(&g_expected_lvl, lvl, __ATOMIC_RELEASE);

    if (lvl == 0) {
        __atomic_store_n(&g_active_hb_us, now, __ATOMIC_RELEASE);
        __atomic_store_n(&g_wire_busy, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&g_frame_timeout_us, 0ULL, __ATOMIC_RELEASE);

        d->started_high = (now > d->rise_t) && ((now - d->rise_t) > 3100ULL);
        d->prev_fall_t = d->fall_t;
        d->fall_t = now;

        if (d->in_frame && d->bit >= 0) {
            uint64_t period = (now >= d->prev_fall_t) ? (now - d->prev_fall_t) : 0ULL;
            int first = (d->bit == 0 && d->block == 0);
            if (period < (first ? 4100ULL : 1950ULL) ||
                period > (first ? 4900ULL : 2850ULL)) {
                dec_reset(d, now, 0);
                return;
            }
        }

        if (d->in_frame && d->bit == 9 && d->target_match) {
            __atomic_store_n(&g_ack_rescued_flag, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&g_ack_blip_us, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&g_ack_arm_fall_us, now, __ATOMIC_RELEASE);
        }
        return;
    }

    /* Rising edge */
    d->rise_t = now;
    uint64_t w = (now >= d->fall_t) ? (now - d->fall_t) : 0ULL;

    if (d->started_high && w >= 3350ULL && w <= 4150ULL) {
        memset(&d->cur, 0, sizeof(d->cur));
        d->cur.start_us = d->fall_t;
        d->in_frame = 1;
        d->bit = 0;
        d->block = 0;
        d->cur_byte = 0;
        d->cur_eom = 0;
        d->target_match = 0;
        __atomic_store_n(&g_wire_busy, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&g_frame_timeout_us, now + 4200ULL, __ATOMIC_RELEASE);
        return;
    }

    if (!d->in_frame || d->bit < 0) {
        __atomic_store_n(&g_wire_busy, 0, __ATOMIC_RELEASE);
        return;
    }

    __atomic_store_n(&g_frame_timeout_us, now + 4200ULL, __ATOMIC_RELEASE);

    int val = (w >= 260ULL && w <= 960ULL) ? 1 : (w >= 1150ULL && w <= 2000ULL) ? 0 : -1;
    if (val < 0) {
        dec_reset(d, now, 1);
        return;
    }

    if (d->bit < 8) {
        d->cur_byte = (uint8_t)((d->cur_byte << 1) | (uint8_t)val);
        if (d->bit == 7 && d->block == 0) {
            int init = (d->cur_byte >> 4) & 0xF;
            int dest = d->cur_byte & 0xF;
            if (__atomic_load_n(&g_self_tx_active, __ATOMIC_ACQUIRE) &&
                d->cur_byte == __atomic_load_n(&g_self_tx_hdr, __ATOMIC_ACQUIRE)) {
                d->cur.self_tx = 1;
            } else if (dest == 5 && is_target_src(init) &&
                       !__atomic_load_n(&g_avr_dead, __ATOMIC_ACQUIRE)) {
                d->target_match = 1;
            } else if (init == 5) {
                __atomic_store_n(&g_avr_tx_hdr_us, d->cur.start_us, __ATOMIC_RELEASE);
            }
        } else if (d->bit == 7 && d->block == 1 && d->cur.self_tx) {
            if (d->cur_byte != __atomic_load_n(&g_self_tx_op, __ATOMIC_ACQUIRE))
                d->cur.self_tx = 0;
        }
        d->bit++;
    } else if (d->bit == 8) {
        d->cur_eom = val;
        d->bit++;
    } else if (d->bit == 9) {
        int bcast = (d->block == 0) ? ((d->cur_byte & 0x0Fu) == 0x0Fu)
                                    : ((d->cur.bytes[0] & 0x0Fu) == 0x0Fu);
        int acked = bcast ? (val == 1) : (val == 0);
        if ((uint16_t)w > d->cur.max_ack_us) d->cur.max_ack_us = (uint16_t)w;
        if (d->block < 16 && acked) d->cur.ack_mask |= (uint16_t)(1u << d->block);
        if (d->cur.len < 16)
            d->cur.bytes[d->cur.len++] = d->cur_byte;
        d->cur_byte = 0;
        if (d->cur_eom || !acked) {
            d->cur.end_us = now;
            push_frame_locked(&d->cur);
            d->in_frame = 0;
            d->bit = -1;
            __atomic_store_n(&g_frame_timeout_us, 0ULL, __ATOMIC_RELEASE);
            __atomic_store_n(&g_wire_busy, 0, __ATOMIC_RELEASE);
        } else {
            d->block++;
            d->bit = 0;
        }
    }
}

struct rt_arg {
    int slot;
    int cpu;
};

static void *rt_wire_worker(void *arg)
{
    struct rt_arg *ra = (struct rt_arg *)arg;
    int slot = ra->slot;
    int cpu = ra->cpu;

    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(cpu, &cpuset);
    sched_setaffinity(0, sizeof(cpuset), &cpuset);

    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = 90;
    /* musl stubs sched_setscheduler() with ENOSYS; pthread_setschedparam() + SYS_sched_setscheduler work on both glibc & musl */
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) == 0 ||
        syscall(SYS_sched_setscheduler, 0, SCHED_FIFO, &sp) == 0)
        __atomic_or_fetch(&g_stats.rt_ok_mask, (1u << slot), __ATOMIC_RELAXED);

    while (__atomic_load_n(&g_running, __ATOMIC_ACQUIRE)) {
        uint64_t now = mono_us();
        check_release_pad(now);

        if (!__atomic_load_n(&g_armed, __ATOMIC_RELAXED)) {
            struct timespec ts = { 0, 20000000 }; /* 20ms sleep when disarmed */
            nanosleep(&ts, NULL);
            continue;
        }

        int lvl = (int)(g_regs[REG_RTCR0] >> 31);
        uint64_t arm = __atomic_load_n(&g_ack_arm_fall_us, __ATOMIC_ACQUIRE);

        /* 1. WAIT-FREE RESCUE ACK TRIGGER */
        if (arm && lvl == 1) {
            uint64_t dt = (now >= arm) ? (now - arm) : 0ULL;
            if (dt >= 350ULL && dt <= 1040ULL &&
                __atomic_load_n(&g_ack_rescued_flag, __ATOMIC_RELAXED) == 0) {
                int zero = 0;
                if (__atomic_compare_exchange_n(&g_ack_rescued_flag, &zero, 1, 0,
                                                __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                    uint32_t cur_cr0 = g_regs[REG_CR0];
                    if ((cur_cr0 & CR0_MODE_MASK) == CR0_MODE_NORMAL &&
                        (cur_cr0 & CR0_TEST_PAD_EN) &&
                        (cur_cr0 & CR0_TEST_DATA) == 0) {
                        uint32_t test_cr0 = (cur_cr0 & ~CR0_MODE_MASK) | CR0_MODE_TEST;
                        __atomic_store_n(&g_cr0_restore, cur_cr0, __ATOMIC_RELAXED);
                        __atomic_store_n(&g_release_at_us, arm + 1500ULL, __ATOMIC_RELEASE);
                        __atomic_fetch_add(&g_rescue_seq, 1, __ATOMIC_RELEASE);
                        g_regs[REG_CR0] = test_cr0;
                        __sync_synchronize();
                        uint64_t t_pull = mono_us();
                        __atomic_store_n(&g_ack_blip_us,
                            (uint32_t)((t_pull >= now) ? (t_pull - now + 2ULL) : 2ULL),
                            __ATOMIC_RELAXED);
                        __atomic_fetch_add(&g_stats.rescued_bytes, 1, __ATOMIC_RELAXED);
                        continue;
                    } else {
                        __atomic_store_n(&g_ack_rescued_flag, 0, __ATOMIC_RELEASE);
                    }
                }
            }
        }

        /* 2. EDGE-TRIGGERED DECODER CHECK */
        int need_dec = 0;
        if (arm) {
            uint64_t dt = (now >= arm) ? (now - arm) : 0ULL;
            int resc = __atomic_load_n(&g_ack_rescued_flag, __ATOMIC_ACQUIRE);
            uint64_t rel = __atomic_load_n(&g_release_at_us, __ATOMIC_ACQUIRE);
            if ((resc && rel == 0ULL && (lvl == 1 || dt > 1950ULL)) ||
                (!resc && lvl == 1 && dt > 1040ULL) ||
                dt > 2200ULL) {
                need_dec = 1;
            }
        } else {
            if (lvl != __atomic_load_n(&g_expected_lvl, __ATOMIC_ACQUIRE)) {
                need_dec = 1;
            } else {
                uint64_t ft = __atomic_load_n(&g_frame_timeout_us, __ATOMIC_RELAXED);
                if (ft && now >= ft)
                    need_dec = 1;
            }
        }

        if (need_dec) {
            if (!__atomic_test_and_set(&g_dec_lock, __ATOMIC_ACQUIRE)) {
                uint64_t t2 = mono_us();
                int l2 = (int)(g_regs[REG_RTCR0] >> 31);
                dec_event_locked(t2, l2);
                __atomic_clear(&g_dec_lock, __ATOMIC_RELEASE);
            }
            continue;
        }

        /* 3. IDLE SLEEP vs ACTIVE SPIN + TELEMETRY */
        int busy = __atomic_load_n(&g_wire_busy, __ATOMIC_ACQUIRE);
        uint64_t rel = __atomic_load_n(&g_release_at_us, __ATOMIC_ACQUIRE);
        if (!busy && lvl == 1 && !rel && !arm) {
            struct timespec ts = { 0, 300000 }; /* 300us idle sleep */
            nanosleep(&ts, NULL);
        } else if (busy) {
            uint64_t hb = __atomic_load_n(&g_active_hb_us, __ATOMIC_ACQUIRE);
            if (now > hb + 50ULL) {
                uint64_t dt = now - hb;
                if (__atomic_compare_exchange_n(&g_active_hb_us, &hb, now, 1,
                                                __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                    if (dt < 50000ULL && (uint32_t)dt > g_stats.max_gap_us)
                        g_stats.max_gap_us = (uint32_t)dt;
                    if (dt > 500ULL && dt < 50000ULL)
                        __atomic_fetch_add(&g_stats.shared_gaps, 1, __ATOMIC_RELAXED);
                }
            }
        }
    }

    force_release_pad();
    return NULL;
}

/* ==================== Unified Hardware CEC TX ==================== */

static int tx_hw_acquire_excl(void)
{
    int cec_fd = open("/dev/cec0", O_RDWR);
    if (cec_fd < 0)
        return -2;

    uint32_t mode = CEC_MODE_EXCL_INITIATOR;
    for (int tries = 0; tries < 60; tries++) {
        if (ioctl(cec_fd, IOCTL_CEC_S_MODE, &mode) == 0)
            return cec_fd;
        struct timespec ts = { 0, 4000000 };
        nanosleep(&ts, NULL);
    }
    close(cec_fd);
    return -3;
}

static int tx_hw_send_locked(uint8_t init_addr, uint8_t dest_addr, const uint8_t *payload,
                             int payload_len, int max_attempts)
{
    uint64_t tx_timeout_us = (uint64_t)(90 + (payload_len + 1) * 32) * 1000ULL;

    int rc = -4;
    for (int attempt = 0; attempt < max_attempts; attempt++) {
        uint64_t wait_start = mono_us();
        int hw_free = 0;
        while (mono_us() - wait_start < 220000ULL) {
            uint64_t waited = mono_us() - wait_start;
            uint32_t txst = g_regs[REG_TXCR0];
            int tx_en  = (txst & TXCR0_EN) != 0;
            /* Also wait briefly for any pending kernel TX completion IRQ to clear TXCR0_INT */
            int tx_int = ((txst & TXCR0_INT) != 0) && (waited < 60000ULL);
            uint64_t rel = __atomic_load_n(&g_release_at_us, __ATOMIC_ACQUIRE);
            uint64_t arm = __atomic_load_n(&g_ack_arm_fall_us, __ATOMIC_ACQUIRE);
            int wbusy = __atomic_load_n(&g_wire_busy, __ATOMIC_ACQUIRE);
            if (!tx_en && !tx_int && !rel && !arm && !wbusy) {
                hw_free = 1;
                break;
            }
            struct timespec ts = { 0, 500000 };
            nanosleep(&ts, NULL);
        }
        if (!hw_free) {
            rc = -5;
            break;
        }

        g_regs[REG_TXCR0] = TXCR0_RST;
        __sync_synchronize();
        g_regs[REG_TXCR0] = 0;
        __sync_synchronize();

        if (payload_len > 0) {
            uint32_t w0 = 0, w1 = 0;
            for (int i = 0; i < payload_len && i < 4; i++)
                w0 |= ((uint32_t)payload[i]) << (24 - 8 * i);
            g_regs[REG_TXDR1] = w0;
            if (payload_len > 4) {
                for (int i = 4; i < payload_len; i++)
                    w1 |= ((uint32_t)payload[i]) << (24 - 8 * (i - 4));
                g_regs[REG_TXDR2] = w1;
            }
            g_regs[REG_TXDR0] = UINT32_C(0x40) | (uint32_t)payload_len;
            __sync_synchronize();
        }

        {
            uint8_t hdr = (uint8_t)(((init_addr & 0xFu) << 4) | (dest_addr & 0xFu));
            __atomic_store_n(&g_self_tx_hdr, hdr, __ATOMIC_RELAXED);
            __atomic_store_n(&g_self_tx_op, payload_len > 0 ? payload[0] : 0, __ATOMIC_RELAXED);
            __atomic_store_n(&g_self_tx_active, 1, __ATOMIC_RELEASE);
        }

        uint32_t seq0 = __atomic_load_n(&g_rescue_seq, __ATOMIC_ACQUIRE);
        uint32_t txcr0 = TXCR0_ADDR_EN | (((uint32_t)init_addr & 0xFu) << 16) |
                         (((uint32_t)dest_addr & 0xFu) << 8) | TXCR0_EN;
        g_regs[REG_TXCR0] = txcr0;
        __sync_synchronize();

        uint64_t tx_start = mono_us();
        uint64_t rescue_seen_at = 0;
        int done = 0;
        int rescue_aborted = 0;
        uint32_t final_st = 0;

        while (mono_us() - tx_start < tx_timeout_us) {
            final_st = g_regs[REG_TXCR0];
            if ((final_st & TXCR0_EN) == 0) {
                done = 1;
                break;
            }
            if (__atomic_load_n(&g_rescue_seq, __ATOMIC_ACQUIRE) != seq0) {
                if (!rescue_seen_at) {
                    rescue_seen_at = mono_us();
                } else if (mono_us() - rescue_seen_at > 25000ULL &&
                           __atomic_load_n(&g_release_at_us, __ATOMIC_ACQUIRE) == 0ULL) {
                    rescue_aborted = 1;
                    break;
                }
            }
            struct timespec ts = { 0, 1000000 };
            nanosleep(&ts, NULL);
        }

        __atomic_store_n(&g_self_tx_active, 0, __ATOMIC_RELEASE);

        if (!done) {
            g_regs[REG_TXCR0] = TXCR0_RST;
            __sync_synchronize();
            g_regs[REG_TXCR0] = 0;
            __sync_synchronize();
            rc = -6;
            if (attempt + 1 < max_attempts) {
                struct timespec ts = { 0, rescue_aborted ? 8000000 : 12000000 };
                nanosleep(&ts, NULL);
                continue;
            }
            break;
        }

        if (final_st & TXCR0_INT) {
            g_regs[REG_TXCR0] = TXCR0_INT;
            __sync_synchronize();
        }
        g_regs[REG_TXCR0] = 0;
        __sync_synchronize();

        if (final_st & TXCR0_EOM) {
            rc = 0;
            break;
        }
        rc = -7;
        if (attempt + 1 < max_attempts) {
            struct timespec ts = { 0, 15000000 };
            nanosleep(&ts, NULL);
        }
    }
    return rc;
}

static int tx_hw_frame(uint8_t init_addr, uint8_t dest_addr, const uint8_t *payload, int payload_len,
                       int max_attempts, int count_as_spoof)
{
    if (payload_len < 0 || payload_len > 8)
        return -1;

    pthread_mutex_lock(&g_tx_mu);
    int cec_fd = tx_hw_acquire_excl();
    if (cec_fd < 0) {
        pthread_mutex_unlock(&g_tx_mu);
        if (count_as_spoof) __atomic_fetch_add(&g_stats.spoof_tx_fail, 1, __ATOMIC_RELAXED);
        return cec_fd;
    }

    int rc = tx_hw_send_locked(init_addr, dest_addr, payload, payload_len, max_attempts);

    close(cec_fd);
    pthread_mutex_unlock(&g_tx_mu);
    if (count_as_spoof) {
        if (rc == 0) __atomic_fetch_add(&g_stats.spoof_tx_ok, 1, __ATOMIC_RELAXED);
        else         __atomic_fetch_add(&g_stats.spoof_tx_fail, 1, __ATOMIC_RELAXED);
    }
    return rc;
}

/* Send 05:44:<key> followed immediately by 05:45 under a single exclusive /dev/cec0 session */
static int tx_hw_key_pair(uint8_t key)
{
    pthread_mutex_lock(&g_tx_mu);
    int cec_fd = tx_hw_acquire_excl();
    if (cec_fd < 0) {
        pthread_mutex_unlock(&g_tx_mu);
        return cec_fd;
    }

    uint8_t press[2] = { 0x44, key };
    int rc = tx_hw_send_locked(0, 5, press, 2, 2);
    if (rc == 0) {
        struct timespec gap = { 0, 4000000 }; /* 4ms before release */
        nanosleep(&gap, NULL);
        uint8_t rel_op = 0x45;
        (void)tx_hw_send_locked(0, 5, &rel_op, 1, 2);
    }

    close(cec_fd);
    pthread_mutex_unlock(&g_tx_mu);
    return rc;
}

/* ==================== Dynamic AVR Profile Learning & Prediction ==================== */

static void update_avr_profile_from_frame(const struct wire_frame *f)
{
    if (f->len < 2 || f->self_tx)
        return;
    int init = (f->bytes[0] >> 4) & 0xF;
    if (init != 5)
        return;
    uint8_t op = f->bytes[1];

    pthread_mutex_lock(&g_prof_mu);
    if (op == 0x84 && f->len >= 5) {
        g_avr.pa = (uint16_t)(((uint16_t)f->bytes[2] << 8) | f->bytes[3]);
        g_avr.valid_mask |= 0x01u;
    } else if (op == 0x87 && f->len >= 5) {
        g_avr.vendor_id[0] = f->bytes[2];
        g_avr.vendor_id[1] = f->bytes[3];
        g_avr.vendor_id[2] = f->bytes[4];
        g_avr.valid_mask |= 0x02u;
    } else if (op == 0x9E && f->len >= 3) {
        g_avr.cec_version = f->bytes[2];
        g_avr.valid_mask |= 0x04u;
    } else if (op == 0xA6 && f->len >= 4) {
        int flen = f->len - 2;
        if (flen > 8) flen = 8;
        memcpy(g_avr.features, &f->bytes[2], (size_t)flen);
        g_avr.features_len = (uint8_t)flen;
        g_avr.valid_mask |= 0x08u;
    } else if ((op == 0x7E || op == 0x72) && f->len >= 3) {
        g_avr.sam_on = f->bytes[2] ? 1u : 0u;
        g_avr.valid_mask |= 0x10u;
        __atomic_store_n(&g_sam_updated_us, f->end_us, __ATOMIC_RELEASE);
    } else if (op == 0x7A && f->len >= 3 && (f->bytes[2] & 0x7F) <= 100) {
        g_avr.valid_mask |= 0x20u;
        uint8_t cur_lvl = f->bytes[2] & 0x7Fu;
        if (g_pending_steps == 0 && g_cal_prev_vol <= 100 && g_cal_key_count > 0 && g_cal_key_count <= 4) {
            int delta = (int)cur_lvl - (int)g_cal_prev_vol;
            if ((g_cal_dir > 0 && delta > 0) || (g_cal_dir < 0 && delta < 0)) {
                if (delta < 0) delta = -delta;
                if (delta > 0 && delta <= 12) {
                    uint32_t est_x10 = 0;
                    if (g_cal_key_count == 1)      est_x10 = (uint32_t)(delta * 10);
                    else if (g_cal_key_count == 2) est_x10 = (uint32_t)(delta * 5);
                    else if (g_cal_key_count == 3) est_x10 = (uint32_t)((delta * 10 + 1) / 3);
                    else                           est_x10 = (uint32_t)((delta * 10 + 2) >> 2);
                    if (est_x10 >= 5 && est_x10 <= 40) {
                        g_step_x10 = (g_step_x10 * 3u + est_x10) >> 2;
                        g_stats.step_size_x10 = g_step_x10;
                    }
                }
            }
        }
        g_cal_prev_vol = cur_lvl;
        g_cal_key_count = 0;
        g_cal_dir = 0;
    }
    g_stats.avr_profile_mask = g_avr.valid_mask;
    pthread_mutex_unlock(&g_prof_mu);
}

static uint8_t predict_vol_byte(void)
{
    uint32_t vb = __atomic_load_n(&g_vol_byte, __ATOMIC_ACQUIRE);
    if (vb == 0xFF)
        return 0xFF;
    int lvl = (int)(vb & 0x7Fu);
    int mute = (int)((vb >> 7) & 1u);
    if (g_pending_steps != 0) {
        int delta = (g_pending_steps * (int)g_step_x10) / 10;
        if (delta == 0) delta = (g_pending_steps > 0) ? 1 : -1;
        lvl += delta;
        if (lvl < 0) lvl = 0;
        if (lvl > 100) lvl = 100;
    }
    if (g_pending_mute)
        mute ^= 1;
    return (uint8_t)(lvl | (mute ? 0x80 : 0));
}

static int query_avr_vol_cec(void)
{
    uint64_t t0 = mono_us();
    uint8_t op = 0x71;
    int rc = tx_hw_frame(0, 5, &op, 1, 2, 0);
    if (rc != 0)
        return rc;
    uint64_t dl = mono_us() + 180000ULL;
    while (mono_us() < dl) {
        if (__atomic_load_n(&g_vol_updated_us, __ATOMIC_ACQUIRE) > t0)
            return 0;
        struct timespec ts = { 0, 5000000 };
        nanosleep(&ts, NULL);
    }
    return -8;
}

static uint8_t get_reply_vol_byte(void)
{
    uint8_t pred = predict_vol_byte();
    if (pred != 0xFF)
        return pred;
    query_avr_vol_cec();
    pred = predict_vol_byte();
    return (pred != 0xFF) ? pred : 0x32;
}

static int wait_for_avr_reply(volatile uint64_t *ts_var, uint64_t after_us, uint32_t wait_ms)
{
    uint64_t deadline = mono_us() + (uint64_t)wait_ms * 1000ULL;
    int extended = 0;
    while (mono_us() < deadline) {
        if (__atomic_load_n(ts_var, __ATOMIC_ACQUIRE) > after_us)
            return 1;
        if (!extended && __atomic_load_n(&g_avr_tx_hdr_us, __ATOMIC_ACQUIRE) > after_us) {
            extended = 1;
            uint64_t new_dl = mono_us() + 65000ULL;
            if (new_dl > deadline) deadline = new_dl;
        }
        struct timespec ts = { 0, 4000000 };
        nanosleep(&ts, NULL);
    }
    return (__atomic_load_n(ts_var, __ATOMIC_ACQUIRE) > after_us) ? 1 : 0;
}

static void queue_cec_replay(uint8_t key, int from_tv0, uint16_t resc_mask, uint16_t blip_us, int is_fallback)
{
    uint64_t now = mono_us();
    if (key == 0x41) {
        if (g_pending_steps < 0) {
            g_pending_steps++;
            __atomic_fetch_add(&g_stats.replay_coalesced, 1, __ATOMIC_RELAXED);
        } else if (g_pending_steps < MAX_PENDING_STEPS) {
            g_pending_steps++;
        }
        g_pending_since_us = now;
    } else if (key == 0x42) {
        if (g_pending_steps > 0) {
            g_pending_steps--;
            __atomic_fetch_add(&g_stats.replay_coalesced, 1, __ATOMIC_RELAXED);
        } else if (g_pending_steps > -MAX_PENDING_STEPS) {
            g_pending_steps--;
        }
        g_pending_since_us = now;
    } else if (key == 0x43) {
        if (!g_pending_mute) {
            g_pending_mute = 1;
            g_pending_since_us = now;
        }
    }

    shield_log("%s key=0x%02x (mask=0x%x blip=%uus) -> CEC queue steps=%+d mute=%d",
               is_fallback ? "EXT_FALLBACK" : (from_tv0 ? "TV0_QUEUE" : "RESCUED"),
               key, resc_mask, blip_us, g_pending_steps, g_pending_mute);
}

static void push_ext_event(uint8_t key, int from_tv0, uint16_t resc_mask, uint16_t blip_us)
{
    __atomic_store_n(&g_last_ext_push_us, mono_us(), __ATOMIC_RELEASE);
    pthread_mutex_lock(&g_ext_mu);
    int next = (g_ext_head + 1) & (EXT_QUEUE_SIZE - 1);
    if (next != g_ext_tail) {
        g_ext_q[g_ext_head].key = key;
        g_ext_q[g_ext_head].from_tv0 = (uint8_t)(from_tv0 ? 1 : 0);
        g_ext_head = next;
        pthread_cond_signal(&g_ext_cv);
    }
    pthread_mutex_unlock(&g_ext_mu);

    shield_log("%s key=0x%02x (mask=0x%x blip=%uus) -> EXT backend queue",
               from_tv0 ? "TV0_EXT" : "RESCUED", key, resc_mask, blip_us);
}

static void apply_missed_key(uint8_t key, int from_tv0, uint16_t resc_mask, uint16_t blip_us)
{
    if (__atomic_load_n(&g_use_ext_backend, __ATOMIC_RELAXED)) {
        push_ext_event(key, from_tv0, resc_mask, blip_us);
        return;
    }
    queue_cec_replay(key, from_tv0, resc_mask, blip_us, 0);
}

static void handle_frame(const struct wire_frame *f)
{
    if (f->len == 0)
        return;

    update_avr_profile_from_frame(f);

    if (!__atomic_load_n(&g_armed, __ATOMIC_RELAXED) ||
        __atomic_load_n(&g_avr_dead, __ATOMIC_ACQUIRE))
        return;

    int init = (f->bytes[0] >> 4) & 0xF;
    int dest = f->bytes[0] & 0xF;

    if (shield_log_get_level() >= 2 && (is_target_src(init) || init == 5)) {
        char hex[64];
        int pos = 0;
        for (int i = 0; i < f->len && pos < 56; i++)
            pos += snprintf(hex + pos, sizeof(hex) - (size_t)pos, "%s%02x", i ? ":" : "", f->bytes[i]);
        shield_log_v("WIRE %-18s ack=0x%x resc=0x%x max_ack=%uus blip=%uus self=%u",
                     hex, f->ack_mask, f->rescued_mask, f->max_ack_us, f->max_blip_us, f->self_tx);
    }

    /* ==================== CASE 1: Any Shielded Source -> Audio System (5) ==================== */
    if (dest == 5 && is_target_src(init)) {
        __atomic_fetch_add(&g_stats.src_to_avr_frames, 1, __ATOMIC_RELAXED);
        int rescued = (f->rescued_mask != 0);
        if (f->len == 1)
            return;

        uint8_t op = f->bytes[1];

        /* 1A. Volume / Mute press */
        if (op == 0x44 && f->len >= 3) {
            uint8_t key = f->bytes[2];
            if (key == 0x41 || key == 0x42 || key == 0x43) {
                if (rescued) {
                    g_cal_key_count = 0;
                    g_cal_dir = 0;
                    apply_missed_key(key, 0, f->rescued_mask, f->max_blip_us);
                } else {
                    __atomic_store_n(&g_last_native_key_us, f->end_us, __ATOMIC_RELEASE);
                    if (key == 0x41 || key == 0x42) {
                        int dir = (key == 0x41) ? 1 : -1;
                        if (g_cal_dir != 0 && g_cal_dir != dir) {
                            g_cal_key_count = 0;
                            g_cal_dir = 0;
                        } else {
                            g_cal_dir = dir;
                            g_cal_key_count++;
                        }
                    }
                }
            }
            return;
        }

        /* 1B. Give Audio Status (0x71) */
        if (op == 0x71) {
            __atomic_or_fetch(&g_src_audio_cap_mask, (1u << init), __ATOMIC_RELAXED);
            int avr_replied = rescued ? 0 : wait_for_avr_reply(&g_avr_reply_audio_us[init], f->start_us, 105);
            if (!avr_replied) {
                if (__atomic_load_n(&g_use_ext_backend, __ATOMIC_RELAXED)) {
                    uint64_t pushed = __atomic_load_n(&g_last_ext_push_us, __ATOMIC_ACQUIRE);
                    if (pushed && (mono_us() - pushed) < 80000ULL) {
                        uint64_t dl = mono_us() + 45000ULL;
                        while (mono_us() < dl &&
                               __atomic_load_n(&g_vol_updated_us, __ATOMIC_ACQUIRE) < pushed) {
                            struct timespec ts = { 0, 3000000 };
                            nanosleep(&ts, NULL);
                        }
                    }
                }
                uint8_t vb = get_reply_vol_byte();
                uint8_t pl[2] = { 0x7A, vb };
                int rc = tx_hw_frame(5, (uint8_t)init, pl, 2, 3, 1);
                if (rc == 0)
                    __atomic_store_n(&g_src_known_vol[init], (uint32_t)vb, __ATOMIC_RELEASE);
                shield_log("SPOOF 5%x:7a:%02x (vol=%d mute=%d pend=%+d resc=%d) rc=%d",
                           init, vb, vb & 0x7F, vb >> 7, g_pending_steps, rescued, rc);
            }
            return;
        }

        /* 1C. Give System Audio Mode Status (0x7D) */
        if (op == 0x7D) {
            __atomic_or_fetch(&g_src_audio_cap_mask, (1u << init), __ATOMIC_RELAXED);
            int avr_replied = rescued ? 0 : wait_for_avr_reply(&g_avr_reply_sam_us[init], f->start_us, 105);
            if (!avr_replied) {
                pthread_mutex_lock(&g_prof_mu);
                uint8_t sam = (g_avr.valid_mask & 0x10u) ? g_avr.sam_on : 1u;
                pthread_mutex_unlock(&g_prof_mu);
                uint8_t pl[2] = { 0x7E, sam };
                int rc = tx_hw_frame(5, (uint8_t)init, pl, 2, 3, 1);
                shield_log("SPOOF 5%x:7e:%02x (resc=%d) rc=%d", init, sam, rescued, rc);
            }
            return;
        }

        /* 1D. Wake / Discovery queries */
        if (op == 0x83) {
            if (rescued || !wait_for_avr_reply(&g_avr_reply_pa_us, f->start_us, 145)) {
                pthread_mutex_lock(&g_prof_mu);
                int ok = (g_avr.valid_mask & 0x01u) != 0;
                uint16_t pa = g_avr.pa;
                pthread_mutex_unlock(&g_prof_mu);
                if (ok) {
                    uint8_t pl[4] = { 0x84, (uint8_t)(pa >> 8), (uint8_t)(pa & 0xFF), 0x05 };
                    int rc = tx_hw_frame(5, 0x0F, pl, 4, 3, 1);
                    shield_log("SPOOF 5f:84:%04x:05 (resc=%d) rc=%d", pa, rescued, rc);
                }
            }
            return;
        }
        if (op == 0x8F) {
            if (rescued || !wait_for_avr_reply(&g_avr_reply_pwr_us[init], f->start_us, 105)) {
                uint8_t pl[2] = { 0x90, 0x00 };
                int rc = tx_hw_frame(5, (uint8_t)init, pl, 2, 3, 1);
                shield_log("SPOOF 5%x:90:00 (resc=%d) rc=%d", init, rescued, rc);
            }
            return;
        }
        if (op == 0x9F) {
            if (rescued || !wait_for_avr_reply(&g_avr_reply_ver_us[init], f->start_us, 105)) {
                pthread_mutex_lock(&g_prof_mu);
                uint8_t ver = (g_avr.valid_mask & 0x04u) ? g_avr.cec_version : 0x05u;
                pthread_mutex_unlock(&g_prof_mu);
                uint8_t pl[2] = { 0x9E, ver };
                int rc = tx_hw_frame(5, (uint8_t)init, pl, 2, 3, 1);
                shield_log("SPOOF 5%x:9e:%02x (resc=%d) rc=%d", init, ver, rescued, rc);
            }
            return;
        }
        if (op == 0x8C) {
            if (rescued || !wait_for_avr_reply(&g_avr_reply_vid_us, f->start_us, 145)) {
                pthread_mutex_lock(&g_prof_mu);
                int ok = (g_avr.valid_mask & 0x02u) != 0;
                uint8_t vid[3] = { g_avr.vendor_id[0], g_avr.vendor_id[1], g_avr.vendor_id[2] };
                pthread_mutex_unlock(&g_prof_mu);
                if (ok) {
                    uint8_t pl[4] = { 0x87, vid[0], vid[1], vid[2] };
                    int rc = tx_hw_frame(5, 0x0F, pl, 4, 3, 1);
                    shield_log("SPOOF 5f:87:%02x:%02x:%02x (resc=%d) rc=%d",
                               vid[0], vid[1], vid[2], rescued, rc);
                }
            }
            return;
        }
        if (op == 0xA5) {
            if (rescued || !wait_for_avr_reply(&g_avr_reply_feat_us, f->start_us, 145)) {
                pthread_mutex_lock(&g_prof_mu);
                int ok = (g_avr.valid_mask & 0x08u) != 0 && g_avr.features_len > 0 && g_avr.features_len <= 7;
                uint8_t pl[8];
                int plen = 0;
                if (ok) {
                    pl[0] = 0xA6;
                    memcpy(&pl[1], g_avr.features, g_avr.features_len);
                    plen = 1 + g_avr.features_len;
                }
                pthread_mutex_unlock(&g_prof_mu);
                if (ok) {
                    int rc = tx_hw_frame(5, 0x0F, pl, plen, 3, 1);
                    shield_log("SPOOF 5f:a6 len=%d (resc=%d) rc=%d", plen, rescued, rc);
                }
            }
            return;
        }
        return;
    }

    /* ==================== CASE 2: Deferred Safety Net — Source -> TV (0) Volume Key ==================== */
    if (__atomic_load_n(&g_tv0_mode, __ATOMIC_RELAXED) == TV0_MODE_AUTO &&
        dest == 0 && is_target_src(init) && f->len >= 3 && f->bytes[1] == 0x44) {
        uint8_t key = f->bytes[2];
        if (key == 0x41 || key == 0x42 || key == 0x43) {
            uint64_t last_s5 = __atomic_load_n(&g_last_src5_key_us[init], __ATOMIC_ACQUIRE);
            uint64_t last_tv = __atomic_load_n(&g_last_tv_fwd_key_us, __ATOMIC_ACQUIRE);
            if ((last_s5 && f->start_us >= last_s5 && (f->start_us - last_s5) < 700000ULL) ||
                (last_tv && f->start_us >= last_tv && (f->start_us - last_tv) < 700000ULL)) {
                shield_log_v("TV0_SUPPRESSED %x0:44:%02x (already delivered to LA 5)", init, key);
                return;
            }
            if (g_tv0_defer_key == 0) {
                g_tv0_defer_key = key;
                g_tv0_defer_src = init;
                g_tv0_defer_us  = f->start_us;
                g_tv0_defer_vol = __atomic_load_n(&g_vol_byte, __ATOMIC_ACQUIRE);
            }
        }
    }
}

static void process_deferred_tv0(uint64_t now)
{
    if (!g_tv0_defer_key)
        return;

    int src = g_tv0_defer_src;
    uint64_t last_s5 = (src >= 1 && src <= 14) ? __atomic_load_n(&g_last_src5_key_us[src], __ATOMIC_ACQUIRE) : 0ULL;
    uint64_t last_tv = __atomic_load_n(&g_last_tv_fwd_key_us, __ATOMIC_ACQUIRE);
    uint64_t vol_ts  = __atomic_load_n(&g_vol_updated_us, __ATOMIC_ACQUIRE);
    uint32_t cur_vol = __atomic_load_n(&g_vol_byte, __ATOMIC_ACQUIRE);

    if ((last_s5 && last_s5 + 700000ULL >= g_tv0_defer_us) ||
        (last_tv && last_tv + 700000ULL >= g_tv0_defer_us) ||
        (vol_ts > g_tv0_defer_us && g_tv0_defer_vol != 0xFF && cur_vol != g_tv0_defer_vol)) {
        shield_log_v("TV0_CANCELLED %x0:44:%02x (handled natively: s5=%d tv=%d vol=%u->%u)",
                     src, g_tv0_defer_key,
                     (last_s5 && last_s5 + 700000ULL >= g_tv0_defer_us) ? 1 : 0,
                     (last_tv && last_tv + 700000ULL >= g_tv0_defer_us) ? 1 : 0,
                     (unsigned)(g_tv0_defer_vol & 0x7Fu), (unsigned)(cur_vol & 0x7Fu));
        g_tv0_defer_key = 0;
        return;
    }

    if (now < g_tv0_defer_us + 380000ULL)
        return;

    uint8_t key = g_tv0_defer_key;
    g_tv0_defer_key = 0;

    __atomic_fetch_add(&g_stats.tv0_fallbacks, 1, __ATOMIC_RELAXED);
    apply_missed_key(key, 1, 0, 0);

    static uint64_t last_snap_us = 0;
    if (now - last_snap_us > 450000ULL && src >= 1 && src <= 14 && src != 5) {
        last_snap_us = now;
        uint8_t sam[2] = { 0x7E, 0x01 };
        int r1 = tx_hw_frame(5, (uint8_t)src, sam, 2, 3, 1);
        uint8_t vb = get_reply_vol_byte();
        uint8_t ast[2] = { 0x7A, vb };
        int r2 = tx_hw_frame(5, (uint8_t)src, ast, 2, 3, 1);
        if (r2 == 0)
            __atomic_store_n(&g_src_known_vol[src], (uint32_t)vb, __ATOMIC_RELEASE);
        shield_log("TV0_FALLBACK %x0:44:%02x -> SNAP 5%x:7e:01(%d) 5%x:7a:%02x(%d)",
                   src, key, src, r1, src, vb, r2);
    }
}

/* ==================== Pure-CEC Replay Queue, Dead-AVR Breaker & Reconcile ==================== */

static void process_cec_replay(void)
{
    if (__atomic_exchange_n(&g_queue_clear_req, 0, __ATOMIC_ACQ_REL)) {
        g_pending_steps = 0;
        g_pending_mute = 0;
        g_need_vol_reconcile = 0;
        g_cal_key_count = 0;
        g_cal_dir = 0;
        g_tv0_defer_key = 0;
    }

    if (!__atomic_load_n(&g_armed, __ATOMIC_RELAXED))
        return;

    uint64_t now = mono_us();

    /* Dead-AVR recovery poll: ping LA 5 every 2.5s via 05:8f (Give Device Power Status) */
    if (__atomic_load_n(&g_avr_dead, __ATOMIC_ACQUIRE)) {
        if (now >= g_last_dead_poll_us + 2500000ULL &&
            !__atomic_load_n(&g_wire_busy, __ATOMIC_ACQUIRE)) {
            g_last_dead_poll_us = now;
            uint8_t ping_op = 0x8F;
            if (tx_hw_frame(0, 5, &ping_op, 1, 1, 0) == 0) {
                __atomic_store_n(&g_avr_dead, 0, __ATOMIC_RELEASE);
                g_stats.avr_dead = 0;
                g_consec_avr_nacks = 0;
                __atomic_fetch_add(&g_stats.avr_announce_seq, 1, __ATOMIC_RELEASE);
                shield_log("AVR_ALIVE: LA 5 answered CEC ping -> resuming ACK shield");
            }
        }
        return;
    }

    process_deferred_tv0(now);

    int rq_steps = __atomic_exchange_n(&g_requeue_steps, 0, __ATOMIC_ACQ_REL);
    int rq_mute  = __atomic_exchange_n(&g_requeue_mute, 0, __ATOMIC_ACQ_REL);
    if (rq_steps != 0 || rq_mute != 0) {
        while (rq_steps > 0) { queue_cec_replay(0x41, 0, 0, 0, 1); rq_steps--; }
        while (rq_steps < 0) { queue_cec_replay(0x42, 0, 0, 0, 1); rq_steps++; }
        if (rq_mute)           queue_cec_replay(0x43, 0, 0, 0, 1);
        now = mono_us();
    }

    if ((g_pending_steps != 0 || g_pending_mute) &&
        now > g_pending_since_us && (now - g_pending_since_us > 1600000ULL)) {
        shield_log("CEC replay expired stale steps=%+d mute=%d", g_pending_steps, g_pending_mute);
        g_pending_steps = 0;
        g_pending_mute = 0;
        return;
    }

    if (g_pending_steps != 0 || g_pending_mute) {
        if (now < g_last_replay_try_us + 50000ULL)
            return;

        uint64_t src_end = __atomic_load_n(&g_src_tx_end_us, __ATOMIC_ACQUIRE);
        uint64_t since_src = (now >= src_end) ? (now - src_end) : 0ULL;
        uint64_t avr_end = __atomic_load_n(&g_avr_tx_end_us, __ATOMIC_ACQUIRE);
        int avr_just_freed = (avr_end > g_pending_since_us && now >= avr_end &&
                              (now - avr_end) >= 8000ULL && (now - avr_end) <= 60000ULL);
        uint64_t waited = (now >= g_pending_since_us) ? (now - g_pending_since_us) : 0ULL;

        if (!avr_just_freed && since_src < 25000ULL && waited < 140000ULL)
            return;
        if (__atomic_load_n(&g_wire_busy, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&g_release_at_us, __ATOMIC_ACQUIRE) != 0ULL)
            return;

        uint8_t key = 0;
        int is_mute = 0;
        if (g_pending_mute) {
            key = 0x43;
            is_mute = 1;
        } else if (g_pending_steps > 0) {
            key = 0x41;
        } else {
            key = 0x42;
        }

        int rc1 = tx_hw_key_pair(key);
        if (rc1 == 0) {
            if (is_mute) g_pending_mute = 0;
            else if (g_pending_steps > 0) g_pending_steps--;
            else g_pending_steps++;

            g_cal_key_count = 0;
            g_cal_dir = 0;
            g_consec_avr_nacks = 0;
            g_last_replay_ok_us = mono_us();
            g_last_replay_try_us = g_last_replay_ok_us;
            g_need_vol_reconcile = 1;
            __atomic_fetch_add(&g_stats.replay_ok, 1, __ATOMIC_RELAXED);

            shield_log("CEC_REPLAY 05:44:%02x+45 OK (rem=%+d mute=%d)",
                       key, g_pending_steps, g_pending_mute);
        } else {
            g_last_replay_try_us = mono_us();
            __atomic_fetch_add(&g_stats.replay_fail, 1, __ATOMIC_RELAXED);
            shield_log("CEC_REPLAY 05:44:%02x rc=%d (will retry, rem=%+d)",
                       key, rc1, g_pending_steps);

            if (rc1 == -7) {
                g_consec_avr_nacks++;
                uint64_t avr_end2 = __atomic_load_n(&g_avr_tx_end_us, __ATOMIC_ACQUIRE);
                uint64_t since_avr = (g_last_replay_try_us >= avr_end2) ? (g_last_replay_try_us - avr_end2) : 0ULL;
                if (g_consec_avr_nacks >= 4 && since_avr > 3000000ULL) {
                    uint8_t ping_op = 0x8F;
                    if (tx_hw_frame(0, 5, &ping_op, 1, 2, 0) != 0) {
                        __atomic_store_n(&g_avr_dead, 1, __ATOMIC_RELEASE);
                        g_stats.avr_dead = 1;
                        g_pending_steps = 0;
                        g_pending_mute = 0;
                        g_tv0_defer_key = 0;
                        g_last_dead_poll_us = mono_us();
                        shield_log("AVR_DEAD: LA 5 failed ping after 4 NACKs -> pausing ACK shield");
                    } else {
                        g_consec_avr_nacks = 0;
                    }
                }
            }
        }
        return;
    }

    if (g_need_vol_reconcile) {
        uint64_t since_ok = (now >= g_last_replay_ok_us) ? (now - g_last_replay_ok_us) : 0ULL;
        uint64_t src_end = __atomic_load_n(&g_src_tx_end_us, __ATOMIC_ACQUIRE);
        uint64_t since_src = (now >= src_end) ? (now - src_end) : 0ULL;
        int have_fresh_vol = (__atomic_load_n(&g_vol_updated_us, __ATOMIC_ACQUIRE) > g_last_replay_ok_us);

        if ((have_fresh_vol && since_src > 60000ULL && since_ok > 40000ULL) ||
            (since_ok > 220000ULL && since_src > 180000ULL)) {
            g_need_vol_reconcile = 0;
            if (!have_fresh_vol)
                query_avr_vol_cec();

            uint32_t real_vb = __atomic_load_n(&g_vol_byte, __ATOMIC_ACQUIRE);
            uint32_t cap = __atomic_load_n(&g_src_audio_cap_mask, __ATOMIC_RELAXED) &
                           __atomic_load_n(&g_src_la_mask, __ATOMIC_RELAXED);
            if (real_vb <= 0xFF && real_vb != 0xFF && cap != 0) {
                for (int la = 1; la <= 14; la++) {
                    if (la == 5 || !((cap >> la) & 1u))
                        continue;
                    uint32_t src_vb = __atomic_load_n(&g_src_known_vol[la], __ATOMIC_ACQUIRE);
                    if (src_vb != real_vb) {
                        uint8_t pl[2] = { 0x7A, (uint8_t)real_vb };
                        int rc = tx_hw_frame(5, (uint8_t)la, pl, 2, 2, 1);
                        if (rc == 0)
                            __atomic_store_n(&g_src_known_vol[la], real_vb, __ATOMIC_RELEASE);
                        shield_log("RECONCILE 5%x:7a:%02x (real=%d prev_src=%d) rc=%d",
                                   la, (unsigned)real_vb, (int)(real_vb & 0x7Fu),
                                   (src_vb <= 0xFF && src_vb != 0xFF) ? (int)(src_vb & 0x7Fu) : -1, rc);
                    }
                }
            }
        }
    }
}

static void *ctrl_worker(void *arg)
{
    (void)arg;
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(0, &cpuset);
    sched_setaffinity(0, sizeof(cpuset), &cpuset);

    while (__atomic_load_n(&g_running, __ATOMIC_ACQUIRE)) {
        int processed = 0;
        for (;;) {
            uint32_t t = __atomic_load_n(&g_ring_tail, __ATOMIC_RELAXED);
            uint32_t h = __atomic_load_n(&g_ring_head, __ATOMIC_ACQUIRE);
            if (t == h)
                break;
            struct wire_frame f = g_ring[t];
            __atomic_store_n(&g_ring_tail, (t + 1u) & (RING_SIZE - 1u), __ATOMIC_RELEASE);
            handle_frame(&f);
            processed = 1;
        }

        process_cec_replay();

        if (!processed) {
            struct timespec ts = { 0, 2000000 };
            nanosleep(&ts, NULL);
        }
    }
    return NULL;
}

/* ==================== Engine Public API ==================== */

int cec_engine_start(uint32_t phys_base, int use_ext_backend, int tv0_mode)
{
    if (g_running)
        return 0;

    memset(&g_stats, 0, sizeof(g_stats));
    memset(&g_dec, 0, sizeof(g_dec));
    memset(&g_avr, 0, sizeof(g_avr));
    for (int i = 0; i < 16; i++) {
        g_avr_reply_audio_us[i] = 0;
        g_avr_reply_sam_us[i] = 0;
        g_avr_reply_pwr_us[i] = 0;
        g_avr_reply_ver_us[i] = 0;
        g_last_src5_key_us[i] = 0;
        g_src_known_vol[i] = 0xFF;
    }

    g_avr.sam_on = 1;
    g_avr.cec_version = 0x05;

    g_use_ext_backend = use_ext_backend ? 1 : 0;
    g_tv0_mode = (tv0_mode == TV0_MODE_OFF) ? TV0_MODE_OFF : TV0_MODE_AUTO;
    g_stats.backend = (uint32_t)g_use_ext_backend;
    g_stats.step_size_x10 = g_step_x10;
    g_stats.last_vol_byte = 0xFF;

    if (phys_base == 0 || (phys_base & 3u) != 0)
        return -1;

    long ps = sysconf(_SC_PAGE_SIZE);
    if (ps <= 0) ps = 4096;
    size_t ofs = (size_t)(phys_base & ((uint32_t)ps - 1u));
    int fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd < 0)
        return -1;
    void *page = mmap(NULL, (size_t)ps, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)(phys_base - ofs));
    close(fd);
    if (page == MAP_FAILED)
        return -2;

    g_map_page = page;
    g_map_size = (size_t)ps;
    g_regs = (volatile uint32_t *)((uint8_t *)page + ofs);

    mlockall(MCL_CURRENT | MCL_FUTURE);

    uint64_t now = mono_us();
    int lvl = (int)(g_regs[REG_RTCR0] >> 31);
    g_dec.bit = -1;
    g_dec.prev_lvl = lvl;
    g_dec.started_high = (lvl == 1);
    g_dec.fall_t = g_dec.rise_t = now;
    __atomic_store_n(&g_expected_lvl, lvl, __ATOMIC_RELEASE);
    __atomic_store_n(&g_ack_arm_fall_us, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_ack_rescued_flag, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_frame_timeout_us, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_active_hb_us, now, __ATOMIC_RELEASE);

    __atomic_store_n(&g_vol_byte, 0xFF, __ATOMIC_RELEASE);
    __atomic_store_n(&g_vol_updated_us, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_sam_updated_us, 0ULL, __ATOMIC_RELEASE);
    g_ring_head = g_ring_tail = 0;
    g_ext_head = g_ext_tail = 0;
    g_release_at_us = 0;
    g_wire_busy = 0;
    g_pending_steps = 0;
    g_pending_mute = 0;
    g_need_vol_reconcile = 0;
    g_cal_prev_vol = 0xFF;
    g_cal_key_count = 0;
    g_cal_dir = 0;
    g_tv0_defer_key = 0;
    g_consec_avr_nacks = 0;
    g_last_dead_poll_us = 0;
    __atomic_store_n(&g_avr_dead, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_probing, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_last_pa_query_us, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_src_audio_cap_mask, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_self_tx_active, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_last_tv_fwd_key_us, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_requeue_steps, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_requeue_mute, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_queue_clear_req, 0, __ATOMIC_RELEASE);
    __atomic_clear(&g_dec_lock, __ATOMIC_RELEASE);
    __atomic_store_n(&g_running, 1, __ATOMIC_RELEASE);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256u * 1024u);

    if (pthread_create(&g_ctrl_thread, &attr, ctrl_worker, NULL) != 0) {
        pthread_attr_destroy(&attr);
        __atomic_store_n(&g_running, 0, __ATOMIC_RELEASE);
        munmap(g_map_page, g_map_size);
        return -3;
    }

    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    static struct rt_arg args[NUM_RT_WORKERS];
    if (ncpu >= 4) {
        g_num_rt_workers = 3;
        args[0].slot = 0; args[0].cpu = 1;
        args[1].slot = 1; args[1].cpu = 2;
        args[2].slot = 2; args[2].cpu = 3;
    } else if (ncpu == 3) {
        g_num_rt_workers = 2;
        args[0].slot = 0; args[0].cpu = 1;
        args[1].slot = 1; args[1].cpu = 2;
    } else if (ncpu == 2) {
        g_num_rt_workers = 2;
        args[0].slot = 0; args[0].cpu = 0;
        args[1].slot = 1; args[1].cpu = 1;
    } else {
        g_num_rt_workers = 1;
        args[0].slot = 0; args[0].cpu = 0;
    }

    for (int i = 0; i < g_num_rt_workers; i++) {
        if (pthread_create(&g_rt_threads[i], &attr, rt_wire_worker, &args[i]) != 0) {
            pthread_attr_destroy(&attr);
            __atomic_store_n(&g_running, 0, __ATOMIC_RELEASE);
            for (int j = 0; j < i; j++)
                pthread_join(g_rt_threads[j], NULL);
            pthread_join(g_ctrl_thread, NULL);
            munmap(g_map_page, g_map_size);
            return -4;
        }
    }
    pthread_attr_destroy(&attr);
    return 0;
}

void cec_engine_configure(int armed, uint32_t src_la_mask, uint16_t avr_pa_hint)
{
    uint32_t clean_mask = src_la_mask & UINT32_C(0x7FDE);
    if (avr_pa_hint != 0) {
        pthread_mutex_lock(&g_prof_mu);
        if (!(g_avr.valid_mask & 0x01u)) {
            g_avr.pa = avr_pa_hint;
            g_avr.valid_mask |= 0x01u;
            g_stats.avr_profile_mask = g_avr.valid_mask;
        }
        pthread_mutex_unlock(&g_prof_mu);
    }
    __atomic_store_n(&g_src_la_mask, clean_mask, __ATOMIC_RELAXED);
    __atomic_store_n(&g_armed, (armed && clean_mask != 0) ? 1 : 0, __ATOMIC_RELEASE);
    g_stats.armed = (armed && clean_mask != 0) ? 1u : 0u;
    g_stats.src_la_mask = clean_mask;
    if (!armed || clean_mask == 0) {
        force_release_pad();
        __atomic_store_n(&g_queue_clear_req, 1, __ATOMIC_RELEASE);
    }
}

void cec_engine_reset_avr_profile(void)
{
    pthread_mutex_lock(&g_prof_mu);
    memset(&g_avr, 0, sizeof(g_avr));
    g_avr.sam_on = 1;
    g_avr.cec_version = 0x05;
    g_stats.avr_profile_mask = 0;
    g_step_x10 = 10;
    g_stats.step_size_x10 = 10;
    g_cal_prev_vol = 0xFF;
    g_cal_key_count = 0;
    g_cal_dir = 0;
    pthread_mutex_unlock(&g_prof_mu);

    __atomic_store_n(&g_vol_byte, 0xFF, __ATOMIC_RELEASE);
    __atomic_store_n(&g_vol_updated_us, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_sam_updated_us, 0ULL, __ATOMIC_RELEASE);
    g_stats.last_vol_byte = 0xFF;
    for (int i = 0; i < 16; i++)
        __atomic_store_n(&g_src_known_vol[i], 0xFF, __ATOMIC_RELEASE);

    __atomic_store_n(&g_avr_dead, 0, __ATOMIC_RELEASE);
    g_stats.avr_dead = 0;
    g_consec_avr_nacks = 0;
    __atomic_store_n(&g_queue_clear_req, 1, __ATOMIC_RELEASE);
    shield_log("AVR profile reset");
}

void cec_engine_invalidate_dynamic_state(void)
{
    pthread_mutex_lock(&g_prof_mu);
    /* Preserve static AVR identity (PA|VID|VER|FEAT = 0x0F); clear dynamic SAM(0x10)|VOL(0x20) */
    g_avr.valid_mask &= UINT32_C(0x0F);
    g_avr.sam_on = 1;
    uint32_t kept = g_avr.valid_mask;
    g_stats.avr_profile_mask = kept;
    g_cal_prev_vol = 0xFF;
    g_cal_key_count = 0;
    g_cal_dir = 0;
    pthread_mutex_unlock(&g_prof_mu);

    __atomic_store_n(&g_vol_byte, 0xFF, __ATOMIC_RELEASE);
    __atomic_store_n(&g_vol_updated_us, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_sam_updated_us, 0ULL, __ATOMIC_RELEASE);
    g_stats.last_vol_byte = 0xFF;
    for (int i = 0; i < 16; i++)
        __atomic_store_n(&g_src_known_vol[i], 0xFF, __ATOMIC_RELEASE);

    __atomic_store_n(&g_avr_dead, 0, __ATOMIC_RELEASE);
    g_stats.avr_dead = 0;
    g_consec_avr_nacks = 0;
    __atomic_store_n(&g_queue_clear_req, 1, __ATOMIC_RELEASE);
    shield_log("AVR dynamic state invalidated (static mask=0x%x)", kept);
}

int cec_engine_poll_la(int la)
{
    if (!g_running || !g_regs || la < 1 || la > 14)
        return -1;
    uint8_t ping_op = 0x8F;
    return tx_hw_frame(0, (uint8_t)la, &ping_op, 1, 1, 0);
}

int cec_engine_probe_avr(int mode)
{
    if (!g_running || !g_regs)
        return -1;

    struct timespec wake = { 0, 15000000 };
    nanosleep(&wake, NULL);

    /* Dynamic audio state first so fast-path nudge has live SAM+volume immediately */
    static const struct { uint8_t op; uint32_t bit; long gap_ms; } queries[] = {
        { 0x7D, 0x10u,  35 },
        { 0x71, 0x20u,  35 },
        { 0x83, 0x01u, 100 },
        { 0x8C, 0x02u,  40 },
        { 0x9F, 0x04u,  40 },
        { 0xA5, 0x08u,  40 },
    };

    size_t qcount = (mode == PROBE_DYNAMIC_ONLY) ? 2u : (sizeof(queries) / sizeof(queries[0]));
    uint64_t wait_us = (mode == PROBE_DYNAMIC_ONLY) ? 140000ULL : 170000ULL;
    long retry_gap_ns = (mode == PROBE_DYNAMIC_ONLY) ? 50000000L : 70000000L;
    long prev_gap_ms = 0;

    __atomic_store_n(&g_probing, 1, __ATOMIC_RELEASE);
    for (size_t i = 0; i < qcount; i++) {
        uint8_t op = queries[i].op;
        uint32_t bit = queries[i].bit;

        if (mode == PROBE_MISSING) {
            pthread_mutex_lock(&g_prof_mu);
            uint32_t cur_mask = g_avr.valid_mask;
            pthread_mutex_unlock(&g_prof_mu);
            if ((cur_mask & bit) && !(op == 0x71 && __atomic_load_n(&g_vol_byte, __ATOMIC_ACQUIRE) == 0xFF))
                continue;
        }

        if (prev_gap_ms > 0) {
            struct timespec gap = { 0, prev_gap_ms * 1000000L };
            nanosleep(&gap, NULL);
        }
        prev_gap_ms = queries[i].gap_ms;

        for (int tries = 0; tries < 2; tries++) {
            uint64_t t0 = mono_us();
            int rc = tx_hw_frame(0, 5, &op, 1, 2, 0);
            if (rc != 0) {
                struct timespec retry_gap = { 0, retry_gap_ns };
                nanosleep(&retry_gap, NULL);
                continue;
            }
            uint64_t dl = mono_us() + wait_us;
            int got = 0;
            while (mono_us() < dl) {
                if (op == 0x71) {
                    if (__atomic_load_n(&g_vol_updated_us, __ATOMIC_ACQUIRE) > t0) { got = 1; break; }
                } else if (op == 0x7D) {
                    if (__atomic_load_n(&g_sam_updated_us, __ATOMIC_ACQUIRE) > t0) { got = 1; break; }
                } else if (op == 0x83) {
                    if (__atomic_load_n(&g_avr_reply_pa_us, __ATOMIC_ACQUIRE) > t0) { got = 1; break; }
                } else {
                    pthread_mutex_lock(&g_prof_mu);
                    uint32_t mask = g_avr.valid_mask;
                    pthread_mutex_unlock(&g_prof_mu);
                    if (mask & bit) { got = 1; break; }
                }
                struct timespec ts = { 0, 6000000 };
                nanosleep(&ts, NULL);
            }
            if (got)
                break;
            if (__atomic_load_n(&g_avr_tx_end_us, __ATOMIC_ACQUIRE) > t0 && op == 0xA5)
                break;
            if (tries == 0) {
                struct timespec retry_gap = { 0, retry_gap_ns };
                nanosleep(&retry_gap, NULL);
            }
        }
    }
    __atomic_store_n(&g_probing, 0, __ATOMIC_RELEASE);

    pthread_mutex_lock(&g_prof_mu);
    uint32_t mask = g_avr.valid_mask;
    shield_log("AVR profile learned (mode=%d): mask=0x%x pa=0x%04x vid=%02x:%02x:%02x ver=0x%02x feat_len=%u sam=%u vol=0x%02x",
               mode, mask, g_avr.pa, g_avr.vendor_id[0], g_avr.vendor_id[1], g_avr.vendor_id[2],
               g_avr.cec_version, g_avr.features_len, g_avr.sam_on,
               (unsigned)__atomic_load_n(&g_vol_byte, __ATOMIC_ACQUIRE));
    pthread_mutex_unlock(&g_prof_mu);
    return (int)mask;
}

int cec_engine_nudge_avr(int src_la)
{
    if (!g_running || !g_regs || src_la < 1 || src_la > 14 || src_la == 5)
        return -1;
    pthread_mutex_lock(&g_prof_mu);
    uint8_t sam_on = (g_avr.valid_mask & 0x10u) ? g_avr.sam_on : 1u;
    pthread_mutex_unlock(&g_prof_mu);
    if (!sam_on)
        return 0;

    uint8_t vb = get_reply_vol_byte();
    uint8_t sam[2] = { 0x7E, 0x01 };
    uint8_t ast[2] = { 0x7A, vb };

    pthread_mutex_lock(&g_tx_mu);
    int cec_fd = tx_hw_acquire_excl();
    if (cec_fd < 0) {
        pthread_mutex_unlock(&g_tx_mu);
        __atomic_fetch_add(&g_stats.spoof_tx_fail, 1, __ATOMIC_RELAXED);
        return cec_fd;
    }

    int r1 = tx_hw_send_locked(5, (uint8_t)src_la, sam, 2, 3);
    if (r1 == 0) __atomic_fetch_add(&g_stats.spoof_tx_ok, 1, __ATOMIC_RELAXED);
    else         __atomic_fetch_add(&g_stats.spoof_tx_fail, 1, __ATOMIC_RELAXED);

    struct timespec gap = { 0, 4000000 };
    nanosleep(&gap, NULL);

    int r2 = tx_hw_send_locked(5, (uint8_t)src_la, ast, 2, 3);
    if (r2 == 0) {
        __atomic_fetch_add(&g_stats.spoof_tx_ok, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&g_src_known_vol[src_la], (uint32_t)vb, __ATOMIC_RELEASE);
    } else {
        __atomic_fetch_add(&g_stats.spoof_tx_fail, 1, __ATOMIC_RELAXED);
    }

    close(cec_fd);
    pthread_mutex_unlock(&g_tx_mu);
    return (r1 == 0 && r2 == 0) ? 0 : (r1 ? r1 : r2);
}

int cec_engine_wait_ext_event(int timeout_ms, uint8_t *out_key, int *out_from_tv0)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    long add_ns = (long)(timeout_ms % 1000) * 1000000L;
    ts.tv_sec += timeout_ms / 1000;
    ts.tv_nsec += add_ns;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }

    pthread_mutex_lock(&g_ext_mu);
    while (g_ext_head == g_ext_tail && __atomic_load_n(&g_running, __ATOMIC_ACQUIRE)) {
        int r = pthread_cond_timedwait(&g_ext_cv, &g_ext_mu, &ts);
        if (r == ETIMEDOUT)
            break;
    }
    if (g_ext_head != g_ext_tail) {
        struct ext_event ev = g_ext_q[g_ext_tail];
        g_ext_tail = (g_ext_tail + 1) & (EXT_QUEUE_SIZE - 1);
        pthread_mutex_unlock(&g_ext_mu);
        if (out_key) *out_key = ev.key;
        if (out_from_tv0) *out_from_tv0 = (int)ev.from_tv0;
        return 1;
    }
    int running = __atomic_load_n(&g_running, __ATOMIC_ACQUIRE);
    pthread_mutex_unlock(&g_ext_mu);
    return running ? 0 : -1;
}

void cec_engine_update_ext_vol(int level, int mute)
{
    if (level < 0 || level > 100)
        return;
    uint32_t vb = (uint32_t)(level | (mute ? 0x80 : 0));
    __atomic_store_n(&g_vol_byte, vb, __ATOMIC_RELEASE);
    __atomic_store_n(&g_vol_updated_us, mono_us(), __ATOMIC_RELEASE);
    g_stats.last_vol_byte = vb;
}

int cec_engine_get_vol_state(int *out_level, int *out_mute)
{
    uint32_t vb = __atomic_load_n(&g_vol_byte, __ATOMIC_ACQUIRE);
    if (vb == 0xFF || vb > 0xFF)
        return -1;
    if (out_level) *out_level = (int)(vb & 0x7Fu);
    if (out_mute)  *out_mute  = (int)((vb >> 7) & 1u);
    return 0;
}

void cec_engine_record_ext_result(int ok)
{
    if (ok) __atomic_fetch_add(&g_stats.replay_ok, 1, __ATOMIC_RELAXED);
    else    __atomic_fetch_add(&g_stats.replay_fail, 1, __ATOMIC_RELAXED);
}

void cec_engine_requeue_cec(uint8_t key)
{
    if (key == 0x41)      __atomic_fetch_add(&g_requeue_steps, 1, __ATOMIC_ACQ_REL);
    else if (key == 0x42) __atomic_fetch_sub(&g_requeue_steps, 1, __ATOMIC_ACQ_REL);
    else if (key == 0x43) __atomic_store_n(&g_requeue_mute, 1, __ATOMIC_RELEASE);
}

void cec_engine_get_stats(shield_stats_t *out)
{
    if (out)
        *out = g_stats;
}

void cec_engine_stop(void)
{
    if (!g_running)
        return;
    __atomic_store_n(&g_armed, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_running, 0, __ATOMIC_RELEASE);

    pthread_mutex_lock(&g_ext_mu);
    pthread_cond_broadcast(&g_ext_cv);
    pthread_mutex_unlock(&g_ext_mu);

    force_release_pad();

    for (int i = 0; i < g_num_rt_workers; i++)
        pthread_join(g_rt_threads[i], NULL);
    g_num_rt_workers = 0;
    pthread_join(g_ctrl_thread, NULL);
    force_release_pad();

    if (g_map_page) {
        munmap(g_map_page, g_map_size);
        g_map_page = NULL;
        g_regs = NULL;
    }
}
