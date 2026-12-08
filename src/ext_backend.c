/*
 * Optional external backend worker thread (config.json "http" and "exec" backends).
 * - Plain http:// uses native POSIX sockets (~8ms LAN latency, zero fork).
 * - https:// delegates to /usr/bin/curl (supports OpenSSL + verify_ssl=false cleanly).
 * - Zero floating point & zero runtime division so it links cleanly on any ARMv7 soft-float toolchain.
 */
#define _POSIX_C_SOURCE 200809L

#include "cec_shield.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <regex.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static pthread_t g_ext_thread;
static int g_ext_started = 0;

struct ext_ctx {
    const shield_config_t *cfg;
    volatile int          *stop_flag;
};
static struct ext_ctx g_ext_ctx;

/* Pure integer unsigned division (no libgcc __aeabi_uidiv needed on -march=armv7-a) */
static uint32_t udiv32(uint32_t num, uint32_t den)
{
    if (den == 0) return 0;
    uint32_t q = 0, r = 0;
    for (int i = 31; i >= 0; i--) {
        r = (r << 1) | ((num >> i) & 1u);
        if (r >= den) {
            r -= den;
            q |= (1u << i);
        }
    }
    return q;
}

static int scale_vol_fixed(int32_t val_milli, int32_t scale_milli, int32_t vmax)
{
    if (val_milli < 0) val_milli = 0;
    uint32_t m = (uint32_t)val_milli;
    if (vmax > 0) {
        /* (m * 100) / vmax, keeping milli scale */
        uint32_t num = (m < 40000000u) ? (m * 100u) : 4000000000u;
        m = udiv32(num + (uint32_t)vmax / 2u, (uint32_t)vmax);
    }
    if (scale_milli > 0) {
        /* (m * scale_milli) / 1000 */
        uint64_t prod = (uint64_t)m * (uint64_t)(uint32_t)scale_milli;
        /* Divide by 1000 via shift+32-bit or compile-time helper on bounded value */
        uint32_t hi_scaled = (prod > UINT32_C(4000000000)) ? UINT32_C(4000000000) : (uint32_t)prod;
        m = (hi_scaled + 500u) / 1000u;
    }
    int lvl = (int)((m + 500u) / 1000u);
    if (lvl < 0) lvl = 0;
    if (lvl > 100) lvl = 100;
    return lvl;
}

static int parse_bool_str(const char *s)
{
    if (!s || !s[0]) return 0;
    if (strcmp(s, "1") == 0 || strcasecmp(s, "true") == 0 ||
        strcasecmp(s, "on") == 0 || strcasecmp(s, "yes") == 0 ||
        strcasecmp(s, "muted") == 0)
        return 1;
    return 0;
}

static void expand_regex_shorthand(const char *src, char *dst, size_t dst_sz)
{
    size_t pos = 0;
    for (size_t i = 0; src[i] && pos + 12 < dst_sz; i++) {
        if (src[i] == '\\' && src[i + 1]) {
            const char *rep = NULL;
            if (src[i + 1] == 'd')      rep = "[0-9]";
            else if (src[i + 1] == 's') rep = "[[:space:]]";
            else if (src[i + 1] == 'w') rep = "[A-Za-z0-9_]";
            if (rep) {
                size_t rl = strlen(rep);
                memcpy(dst + pos, rep, rl);
                pos += rl;
                i++;
                continue;
            }
        }
        dst[pos++] = src[i];
    }
    dst[pos] = '\0';
}

static void parse_response_vol_mute(const char *body,
                                    const char *v_re, const char *m_re,
                                    const char *v_jpath, const char *m_jpath,
                                    int32_t scale_milli, int32_t vmax,
                                    int *out_lvl, int *out_mute)
{
    *out_lvl = -1;
    *out_mute = -1;
    if (!body || !body[0]) return;

    if ((v_jpath && v_jpath[0]) || (m_jpath && m_jpath[0])) {
        json_val_t *root = json_parse(body);
        if (root) {
            if (v_jpath && v_jpath[0]) {
                const json_val_t *v = json_path_get(root, v_jpath);
                if (v) {
                    int32_t m = json_as_milli(v, -1);
                    if (m >= 0) *out_lvl = scale_vol_fixed(m, scale_milli, vmax);
                }
            }
            if (m_jpath && m_jpath[0]) {
                const json_val_t *mv = json_path_get(root, m_jpath);
                if (mv) *out_mute = json_as_bool(mv, 0);
            }
            json_free(root);
        }
    }

    if (*out_lvl < 0 && v_re && v_re[0]) {
        char ere[MAX_STR_MED * 2];
        expand_regex_shorthand(v_re, ere, sizeof(ere));
        regex_t rx;
        if (regcomp(&rx, ere, REG_EXTENDED) == 0) {
            regmatch_t pm[2];
            if (regexec(&rx, body, 2, pm, 0) == 0) {
                regmatch_t g = (pm[1].rm_so >= 0) ? pm[1] : pm[0];
                if (g.rm_so >= 0 && g.rm_eo > g.rm_so) {
                    char tok[64];
                    size_t n = (size_t)(g.rm_eo - g.rm_so);
                    if (n >= sizeof(tok)) n = sizeof(tok) - 1;
                    memcpy(tok, body + g.rm_so, n);
                    tok[n] = '\0';
                    int ok = 0;
                    int32_t m = parse_fixed_milli(tok, &ok);
                    if (ok) *out_lvl = scale_vol_fixed(m, scale_milli, vmax);
                }
            }
            regfree(&rx);
        }
    }

    if (*out_mute < 0 && m_re && m_re[0]) {
        char ere[MAX_STR_MED * 2];
        expand_regex_shorthand(m_re, ere, sizeof(ere));
        regex_t rx;
        if (regcomp(&rx, ere, REG_EXTENDED | REG_ICASE) == 0) {
            regmatch_t pm[2];
            if (regexec(&rx, body, 2, pm, 0) == 0) {
                if (pm[1].rm_so >= 0 && pm[1].rm_eo > pm[1].rm_so) {
                    char tok[32];
                    size_t n = (size_t)(pm[1].rm_eo - pm[1].rm_so);
                    if (n >= sizeof(tok)) n = sizeof(tok) - 1;
                    memcpy(tok, body + pm[1].rm_so, n);
                    tok[n] = '\0';
                    *out_mute = parse_bool_str(tok);
                } else {
                    *out_mute = 1;
                }
            } else {
                *out_mute = 0;
            }
            regfree(&rx);
        }
    }

    if (*out_lvl >= 0 && *out_mute < 0)
        *out_mute = 0;
}

static uint64_t now_ms_mono(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000ULL + (uint64_t)(t.tv_nsec / 1000000L);
}

static int run_subprocess_capture(char *const argv[], int timeout_ms,
                                  char *out_buf, size_t out_sz, int *out_rc)
{
    int pfd[2];
    if (pipe(pfd) != 0) return -1;

    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]); close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        close(pfd[0]);
        dup2(pfd[1], STDOUT_FILENO);
        close(pfd[1]);
        int dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) { dup2(dn, STDERR_FILENO); if (dn > 2) close(dn); }
        execv(argv[0], argv);
        _exit(127);
    }

    close(pfd[1]);
    int fl = fcntl(pfd[0], F_GETFL, 0);
    if (fl >= 0) fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);

    size_t len = 0;
    uint64_t dl = now_ms_mono() + (uint64_t)timeout_ms;
    int timed_out = 0;

    while (len + 1 < out_sz) {
        uint64_t cur = now_ms_mono();
        if (cur >= dl) { timed_out = 1; break; }
        int wm = (int)(dl - cur);
        if (wm > 100) wm = 100;
        struct pollfd pf = { pfd[0], POLLIN, 0 };
        int pr = poll(&pf, 1, wm);
        if (pr > 0) {
            ssize_t r = read(pfd[0], out_buf + len, out_sz - 1 - len);
            if (r > 0) len += (size_t)r;
            else if (r == 0) break;
            else if (errno != EAGAIN && errno != EINTR) break;
        } else if (pr < 0 && errno != EINTR) {
            break;
        }
    }
    close(pfd[0]);
    out_buf[len] = '\0';

    int st = 0;
    if (timed_out) {
        kill(pid, SIGKILL);
        waitpid(pid, &st, 0);
        return -2;
    }
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    if (out_rc) *out_rc = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    return 0;
}

static int http_call_native(const char *method, const char *host, const char *port, const char *path,
                            const http_config_t *hc, const http_endpoint_t *ep,
                            int timeout_ms, char *resp_body, size_t resp_sz, char *err, size_t err_sz)
{
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port, &hints, &res) != 0 || !res) {
        snprintf(err, err_sz, "DNS failed for %.80s", host);
        return -1;
    }

    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        freeaddrinfo(res);
        snprintf(err, err_sz, "socket failed");
        return -1;
    }

    struct timeval tv;
    tv.tv_sec  = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (connect(fd, res->ai_addr, res->ai_addrlen) < 0) {
        int e = errno;
        close(fd);
        freeaddrinfo(res);
        snprintf(err, err_sz, "connect %.64s:%.16s failed (%.48s)", host, port, strerror(e));
        return -1;
    }
    freeaddrinfo(res);

    char req[4096];
    int pos = snprintf(req, sizeof(req),
                       "%s %s HTTP/1.0\r\nHost: %s:%s\r\nConnection: close\r\n",
                       method, path, host, port);

    int has_ct = 0;
    for (int i = 0; i < hc->header_count && pos < (int)sizeof(req) - 256; i++) {
        if (strcasecmp(hc->headers[i].key, "Content-Type") == 0) has_ct = 1;
        pos += snprintf(req + pos, sizeof(req) - (size_t)pos, "%s: %s\r\n",
                        hc->headers[i].key, hc->headers[i].val);
    }
    for (int i = 0; i < ep->header_count && pos < (int)sizeof(req) - 256; i++) {
        if (strcasecmp(ep->headers[i].key, "Content-Type") == 0) has_ct = 1;
        pos += snprintf(req + pos, sizeof(req) - (size_t)pos, "%s: %s\r\n",
                        ep->headers[i].key, ep->headers[i].val);
    }

    size_t blen = strlen(ep->body);
    if (blen > 0) {
        if (ep->body_is_json && !has_ct && pos < (int)sizeof(req) - 128)
            pos += snprintf(req + pos, sizeof(req) - (size_t)pos, "Content-Type: application/json\r\n");
        if (pos < (int)sizeof(req) - 64)
            pos += snprintf(req + pos, sizeof(req) - (size_t)pos, "Content-Length: %u\r\n", (unsigned)blen);
    }
    pos += snprintf(req + pos, sizeof(req) - (size_t)pos, "\r\n");
    if (blen > 0 && (size_t)pos + blen < sizeof(req)) {
        memcpy(req + pos, ep->body, blen);
        pos += (int)blen;
    }

    ssize_t sent = 0;
    while (sent < pos) {
        ssize_t w = send(fd, req + sent, (size_t)(pos - sent), 0);
        if (w <= 0) {
            close(fd);
            snprintf(err, err_sz, "send failed");
            return -1;
        }
        sent += w;
    }

    char raw[8192];
    size_t total = 0;
    while (total + 1 < sizeof(raw)) {
        ssize_t r = recv(fd, raw + total, sizeof(raw) - 1 - total, 0);
        if (r <= 0) break;
        total += (size_t)r;
    }
    close(fd);
    raw[total] = '\0';

    if (total < 12 || strncmp(raw, "HTTP/", 5) != 0) {
        snprintf(err, err_sz, "invalid HTTP response");
        return -1;
    }
    const char *sp = strchr(raw, ' ');
    int status = sp ? atoi(sp + 1) : 0;
    if (status < 200 || status >= 300) {
        snprintf(err, err_sz, "HTTP %d", status);
        return -1;
    }

    const char *hdr_end = strstr(raw, "\r\n\r\n");
    const char *body = hdr_end ? (hdr_end + 4) : "";
    snprintf(resp_body, resp_sz, "%s", body);
    return 0;
}

static int http_call_curl(const char *method, const http_config_t *hc, const http_endpoint_t *ep,
                          int timeout_ms, char *resp_body, size_t resp_sz, char *err, size_t err_sz)
{
    char *argv[48];
    int argc = 0;
    char hdr_buf[MAX_HEADERS * 2][340];
    int hidx = 0;
    char to_str[16];
    int to_sec = (timeout_ms + 999) / 1000;
    if (to_sec < 1) to_sec = 1;
    snprintf(to_str, sizeof(to_str), "%d", to_sec);

    argv[argc++] = "/usr/bin/curl";
    argv[argc++] = "-sS";
    argv[argc++] = "-f";
    argv[argc++] = "--max-time";
    argv[argc++] = to_str;
    argv[argc++] = "-X";
    argv[argc++] = (char *)method;

    int verify = (ep->verify_ssl >= 0) ? ep->verify_ssl : hc->verify_ssl;
    if (!verify) argv[argc++] = "-k";

    int has_ct = 0;
    for (int i = 0; i < hc->header_count && argc < 38; i++) {
        if (strcasecmp(hc->headers[i].key, "Content-Type") == 0) has_ct = 1;
        snprintf(hdr_buf[hidx], sizeof(hdr_buf[hidx]), "%s: %s", hc->headers[i].key, hc->headers[i].val);
        argv[argc++] = "-H";
        argv[argc++] = hdr_buf[hidx++];
    }
    for (int i = 0; i < ep->header_count && argc < 38; i++) {
        if (strcasecmp(ep->headers[i].key, "Content-Type") == 0) has_ct = 1;
        snprintf(hdr_buf[hidx], sizeof(hdr_buf[hidx]), "%s: %s", ep->headers[i].key, ep->headers[i].val);
        argv[argc++] = "-H";
        argv[argc++] = hdr_buf[hidx++];
    }
    if (ep->body[0]) {
        if (ep->body_is_json && !has_ct && argc < 42) {
            argv[argc++] = "-H";
            argv[argc++] = "Content-Type: application/json";
        }
        argv[argc++] = "-d";
        argv[argc++] = (char *)ep->body;
    }
    argv[argc++] = (char *)ep->url;
    argv[argc] = NULL;

    int rc = -1;
    int pr = run_subprocess_capture(argv, timeout_ms + 250, resp_body, resp_sz, &rc);
    if (pr != 0 || rc != 0) {
        snprintf(err, err_sz, pr == -2 ? "curl timeout" : "curl rc=%d", rc);
        return -1;
    }
    return 0;
}

static int invoke_http_endpoint(const http_config_t *hc, const http_endpoint_t *ep,
                                int *out_lvl, int *out_mute, char *err, size_t err_sz)
{
    if (!ep || !ep->configured || !ep->url[0]) {
        snprintf(err, err_sz, "endpoint not configured");
        return -1;
    }

    int timeout_ms = ep->timeout_ms > 0 ? ep->timeout_ms : hc->timeout_ms;
    const char *method = ep->method[0] ? ep->method : "GET";
    char resp[4096];
    resp[0] = '\0';

    if (strncmp(ep->url, "https://", 8) == 0) {
        if (http_call_curl(method, hc, ep, timeout_ms, resp, sizeof(resp), err, err_sz) != 0)
            return -1;
    } else if (strncmp(ep->url, "http://", 7) == 0) {
        const char *p = ep->url + 7;
        const char *slash = strchr(p, '/');
        const char *path = slash ? slash : "/";
        char hostport[256];
        size_t hplen = slash ? (size_t)(slash - p) : strlen(p);
        if (hplen == 0 || hplen >= sizeof(hostport)) {
            snprintf(err, err_sz, "bad url host");
            return -1;
        }
        memcpy(hostport, p, hplen);
        hostport[hplen] = '\0';

        char host[256], port[16];
        char *colon = strchr(hostport, ':');
        if (colon) {
            *colon = '\0';
            snprintf(host, sizeof(host), "%.255s", hostport);
            snprintf(port, sizeof(port), "%.15s", colon + 1);
        } else {
            snprintf(host, sizeof(host), "%.255s", hostport);
            snprintf(port, sizeof(port), "80");
        }
        if (http_call_native(method, host, port, path, hc, ep, timeout_ms, resp, sizeof(resp), err, err_sz) != 0)
            return -1;
    } else {
        snprintf(err, err_sz, "unsupported url scheme");
        return -1;
    }

    const char *v_re = ep->volume_regex[0] ? ep->volume_regex : hc->volume_regex;
    const char *m_re = ep->mute_regex[0]   ? ep->mute_regex   : hc->mute_regex;
    const char *v_jp = ep->volume_json_path[0] ? ep->volume_json_path : hc->volume_json_path;
    const char *m_jp = ep->mute_json_path[0]   ? ep->mute_json_path   : hc->mute_json_path;
    int32_t sc = ep->volume_scale_milli > 0 ? ep->volume_scale_milli : hc->volume_scale_milli;
    int32_t vm = ep->volume_max > 0         ? ep->volume_max         : hc->volume_max;

    parse_response_vol_mute(resp, v_re, m_re, v_jp, m_jp, sc, vm, out_lvl, out_mute);
    return 0;
}

static int handle_http_key(const http_config_t *hc, uint8_t key, int *out_lvl, int *out_mute,
                           char *err, size_t err_sz)
{
    const http_endpoint_t *ep = NULL;
    if (key == 0x41) ep = &hc->vol_up;
    else if (key == 0x42) ep = &hc->vol_down;
    else if (key == 0x43) {
        if (hc->mute_toggle.configured) {
            ep = &hc->mute_toggle;
        } else {
            int cur_lvl = -1, cur_mute = 0;
            if (cec_engine_get_vol_state(&cur_lvl, &cur_mute) != 0 && hc->status.configured) {
                int sl = -1, sm = -1;
                char dummy[64];
                if (invoke_http_endpoint(hc, &hc->status, &sl, &sm, dummy, sizeof(dummy)) == 0) {
                    if (sl >= 0) cec_engine_update_ext_vol(sl, sm > 0 ? 1 : 0);
                    if (sm >= 0) cur_mute = sm;
                }
            }
            ep = cur_mute ? &hc->mute_off : &hc->mute_on;
        }
    }
    return invoke_http_endpoint(hc, ep, out_lvl, out_mute, err, err_sz);
}

static int handle_exec_key(const exec_config_t *ec, uint8_t key, int *out_lvl, int *out_mute,
                           char *err, size_t err_sz)
{
    if (ec->argc <= 0) {
        snprintf(err, err_sz, "exec.command not configured");
        return -1;
    }
    const char *action = (key == 0x41) ? "vol_up" : (key == 0x42) ? "vol_down" : "mute_toggle";
    char *argv[MAX_EXEC_ARGS];
    for (int i = 0; i < ec->argc; i++)
        argv[i] = ec->argv[i];
    argv[ec->argc] = (char *)action;
    argv[ec->argc + 1] = NULL;

    char out[2048];
    int rc = -1;
    int pr = run_subprocess_capture(argv, ec->timeout_ms, out, sizeof(out), &rc);
    if (pr != 0 || rc != 0) {
        snprintf(err, err_sz, pr == -2 ? "exec timeout" : "exec rc=%d", rc);
        return -1;
    }

    parse_response_vol_mute(out, ec->volume_regex, ec->mute_regex,
                            ec->volume_json_path, ec->mute_json_path,
                            ec->volume_scale_milli, ec->volume_max, out_lvl, out_mute);
    if (*out_lvl < 0 && out[0]) {
        /* Fallback convention: "<vol> [<mute>]" or {"volume": 50, "mute": 0} */
        const char *p = out;
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p == '{') {
            parse_response_vol_mute(p, "", "", "volume", "mute",
                                    ec->volume_scale_milli, ec->volume_max, out_lvl, out_mute);
        } else {
            int ok = 0;
            int32_t m = parse_fixed_milli(p, &ok);
            if (ok) {
                *out_lvl = scale_vol_fixed(m, ec->volume_scale_milli, ec->volume_max);
                while (*p && !isspace((unsigned char)*p)) p++;
                while (*p && isspace((unsigned char)*p)) p++;
                *out_mute = *p ? parse_bool_str(p) : 0;
            }
        }
    }
    return 0;
}

static void *ext_worker(void *arg)
{
    struct ext_ctx *ctx = (struct ext_ctx *)arg;
    const shield_config_t *cfg = ctx->cfg;
    const char *btag = (cfg->backend == BACKEND_HTTP) ? "EXT_HTTP" : "EXT_EXEC";

    while (!(*ctx->stop_flag)) {
        uint8_t key = 0;
        int from_tv0 = 0;
        int wrc = cec_engine_wait_ext_event(500, &key, &from_tv0);
        if (wrc < 0) break;
        if (wrc == 0) continue;

        const char *action = (key == 0x41) ? "vol_up" : (key == 0x42) ? "vol_down" : "mute_toggle";
        int lvl = -1, mute = -1;
        char err[160] = "";
        int rc = (cfg->backend == BACKEND_HTTP)
                 ? handle_http_key(&cfg->http, key, &lvl, &mute, err, sizeof(err))
                 : handle_exec_key(&cfg->exec, key, &lvl, &mute, err, sizeof(err));

        if (rc == 0) {
            if (lvl >= 0)
                cec_engine_update_ext_vol(lvl, mute > 0 ? 1 : 0);
            cec_engine_record_ext_result(1);
            shield_log("%s %s OK (vol=%d mute=%d)", btag, action, lvl, mute);
        } else {
            cec_engine_record_ext_result(0);
            if (cfg->fallback_to_cec) {
                cec_engine_requeue_cec(key);
                shield_log("%s %s FAIL (%s) -> fallback to pure CEC", btag, action, err);
            } else {
                shield_log("%s %s FAIL (%s)", btag, action, err);
            }
        }
    }
    return NULL;
}

int ext_backend_start(const shield_config_t *cfg, volatile int *stop_flag)
{
    if (cfg->backend == BACKEND_CEC)
        return 0;
    g_ext_ctx.cfg = cfg;
    g_ext_ctx.stop_flag = stop_flag;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256u * 1024u);
    int rc = pthread_create(&g_ext_thread, &attr, ext_worker, &g_ext_ctx);
    pthread_attr_destroy(&attr);
    if (rc != 0)
        return -1;
    g_ext_started = 1;
    return 0;
}

void ext_backend_stop(void)
{
    if (g_ext_started) {
        pthread_join(g_ext_thread, NULL);
        g_ext_started = 0;
    }
}
