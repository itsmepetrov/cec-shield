#define _POSIX_C_SOURCE 200809L

#include "cec_shield.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

static void copy_lower_trim(char *dst, size_t sz, const char *src)
{
    if (!src || sz == 0) { if (sz) dst[0] = '\0'; return; }
    while (*src && isspace((unsigned char)*src)) src++;
    size_t len = strlen(src);
    while (len > 0 && isspace((unsigned char)src[len - 1])) len--;
    if (len >= sz) len = sz - 1;
    for (size_t i = 0; i < len; i++)
        dst[i] = (char)tolower((unsigned char)src[i]);
    dst[len] = '\0';
}

static void copy_str(char *dst, size_t sz, const char *src)
{
    if (!src || sz == 0) { if (sz) dst[0] = '\0'; return; }
    snprintf(dst, sz, "%s", src);
}

static void add_csv_list(char arr[][MAX_STR_SHORT], int *count, const char *csv)
{
    if (!csv || !csv[0]) return;
    const char *p = csv;
    while (*p && *count < MAX_EXCLUDES) {
        const char *comma = strchr(p, ',');
        char tok[MAX_STR_SHORT];
        size_t len = comma ? (size_t)(comma - p) : strlen(p);
        if (len >= sizeof(tok)) len = sizeof(tok) - 1;
        memcpy(tok, p, len);
        tok[len] = '\0';
        copy_lower_trim(arr[*count], MAX_STR_SHORT, tok);
        if (arr[*count][0]) (*count)++;
        if (!comma) break;
        p = comma + 1;
    }
}

static void parse_headers_obj(const json_val_t *hdrs, http_header_t *out, int *out_cnt)
{
    if (!hdrs || hdrs->type != JSON_OBJ) return;
    for (size_t i = 0; i < hdrs->u.obj.len && *out_cnt < MAX_HEADERS; i++) {
        const char *k = hdrs->u.obj.pairs[i].key;
        const char *v = json_as_str(hdrs->u.obj.pairs[i].val, NULL);
        if (k && v) {
            copy_str(out[*out_cnt].key, sizeof(out[*out_cnt].key), k);
            copy_str(out[*out_cnt].val, sizeof(out[*out_cnt].val), v);
            (*out_cnt)++;
        }
    }
}

static void parse_endpoint(const json_val_t *node, http_endpoint_t *ep)
{
    if (!node) return;
    ep->verify_ssl = -1;
    if (node->type == JSON_STR && node->u.str && node->u.str[0]) {
        ep->configured = 1;
        copy_str(ep->method, sizeof(ep->method), "GET");
        copy_str(ep->url, sizeof(ep->url), node->u.str);
        return;
    }
    if (node->type != JSON_OBJ) return;
    const char *url = json_as_str(json_obj_get(node, "url"), NULL);
    if (!url || !url[0]) return;

    ep->configured = 1;
    copy_str(ep->url, sizeof(ep->url), url);
    const char *m = json_as_str(json_obj_get(node, "method"), "GET");
    for (size_t i = 0; i < sizeof(ep->method) - 1 && m[i]; i++)
        ep->method[i] = (char)toupper((unsigned char)m[i]);

    const json_val_t *body = json_obj_get(node, "body");
    if (body) {
        if (body->type == JSON_STR) {
            copy_str(ep->body, sizeof(ep->body), body->u.str);
        } else if (body->type == JSON_OBJ || body->type == JSON_ARR) {
            if (json_stringify(body, ep->body, sizeof(ep->body)) >= 0)
                ep->body_is_json = 1;
        }
    }

    ep->timeout_ms = json_as_int(json_obj_get(node, "timeout_ms"), 0);
    const json_val_t *vssl = json_obj_get(node, "verify_ssl");
    if (vssl) ep->verify_ssl = json_as_bool(vssl, 1);

    parse_headers_obj(json_obj_get(node, "headers"), ep->headers, &ep->header_count);
    copy_str(ep->volume_regex, sizeof(ep->volume_regex),
             json_as_str(json_obj_get(node, "volume_regex"), ""));
    copy_str(ep->mute_regex, sizeof(ep->mute_regex),
             json_as_str(json_obj_get(node, "mute_regex"), ""));
    copy_str(ep->volume_json_path, sizeof(ep->volume_json_path),
             json_as_str(json_obj_get(node, "volume_json_path"), ""));
    copy_str(ep->mute_json_path, sizeof(ep->mute_json_path),
             json_as_str(json_obj_get(node, "mute_json_path"), ""));
    ep->volume_scale_milli = json_as_milli(json_obj_get(node, "volume_scale"), 0);
    ep->volume_max         = json_as_int(json_obj_get(node, "volume_max"), 0);
}

static int parse_backend_name(const char *s)
{
    if (!s || !s[0]) return -1;
    if (strcasecmp(s, "cec") == 0)  return BACKEND_CEC;
    if (strcasecmp(s, "http") == 0) return BACKEND_HTTP;
    if (strcasecmp(s, "exec") == 0) return BACKEND_EXEC;
    return -1;
}

const char *backend_name_str(int backend)
{
    if (backend == BACKEND_HTTP) return "http";
    if (backend == BACKEND_EXEC) return "exec";
    return "cec";
}

void config_init_defaults(shield_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->backend = BACKEND_CEC;
    cfg->fallback_to_cec = 1;
    cfg->tv0_mode = TV0_MODE_AUTO;
    cfg->only_active_input = 0;
    cfg->auto_hpd_recover = 1;
    cfg->verbose = 0;
    cfg->http.timeout_ms = 400;
    cfg->http.verify_ssl = 1;
    cfg->exec.timeout_ms = 1000;
}

void config_free(shield_config_t *cfg)
{
    if (!cfg) return;
    for (int i = 0; i < cfg->exec.argc; i++) {
        free(cfg->exec.argv[i]);
        cfg->exec.argv[i] = NULL;
    }
    cfg->exec.argc = 0;
}

static char *read_file_all(const char *path)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    struct stat st;
    if (fstat(fileno(fp), &st) != 0 || st.st_size < 0 || st.st_size > 262144) {
        fclose(fp);
        return NULL;
    }
    size_t sz = (size_t)st.st_size;
    char *buf = (char *)malloc(sz + 1);
    if (!buf) { fclose(fp); return NULL; }
    size_t got = fread(buf, 1, sz, fp);
    fclose(fp);
    buf[got] = '\0';
    return buf;
}

int config_load(shield_config_t *cfg, const char *exe_dir, const char *cli_path,
                const char *cli_backend, int cli_verbose, char *err_buf, size_t err_sz)
{
    config_init_defaults(cfg);

    char path[MAX_STR_MED];
    path[0] = '\0';
    int explicit_path = 0;

    if (cli_path && cli_path[0]) {
        copy_str(path, sizeof(path), cli_path);
        explicit_path = 1;
    } else {
        const char *env_p = getenv("CEC_SHIELD_CONFIG");
        if (env_p && env_p[0]) {
            copy_str(path, sizeof(path), env_p);
            explicit_path = 1;
        } else if (exe_dir && exe_dir[0]) {
            snprintf(path, sizeof(path), "%.220s/config.json", exe_dir);
        }
    }

    struct stat st;
    if (path[0] && stat(path, &st) == 0 && S_ISREG(st.st_mode)) {
        char *text = read_file_all(path);
        if (!text) {
            snprintf(err_buf, err_sz, "cannot read %.200s", path);
            return -1;
        }
        json_val_t *root = json_parse(text);
        free(text);
        if (!root || root->type != JSON_OBJ) {
            json_free(root);
            snprintf(err_buf, err_sz, "invalid JSON object in %.200s", path);
            return -1;
        }

        copy_str(cfg->loaded_path, sizeof(cfg->loaded_path), path);

        int b = parse_backend_name(json_as_str(json_obj_get(root, "backend"), NULL));
        if (b >= 0) cfg->backend = b;

        cfg->fallback_to_cec = json_as_bool(json_obj_get(root, "fallback_to_cec"), 1);
        const char *tv0s = json_as_str(json_obj_get(root, "tv0_fallback"), "auto");
        cfg->tv0_mode = (strcasecmp(tv0s, "off") == 0) ? TV0_MODE_OFF : TV0_MODE_AUTO;
        cfg->only_active_input = json_as_bool(json_obj_get(root, "only_active_input"), 0);
        cfg->auto_hpd_recover = json_as_bool(json_obj_get(root, "auto_hpd_recover"), 1);
        cfg->verbose = json_as_bool(json_obj_get(root, "verbose"), 0);

        const json_val_t *ex_in = json_obj_get(root, "exclude_inputs");
        if (ex_in && ex_in->type == JSON_ARR) {
            for (size_t i = 0; i < ex_in->u.arr.len && cfg->exclude_input_count < MAX_EXCLUDES; i++) {
                const char *s = json_as_str(ex_in->u.arr.items[i], NULL);
                if (s && s[0]) {
                    copy_lower_trim(cfg->exclude_inputs[cfg->exclude_input_count], MAX_STR_SHORT, s);
                    if (cfg->exclude_inputs[cfg->exclude_input_count][0])
                        cfg->exclude_input_count++;
                }
            }
        }
        const json_val_t *ex_nm = json_obj_get(root, "exclude_names");
        if (ex_nm && ex_nm->type == JSON_ARR) {
            for (size_t i = 0; i < ex_nm->u.arr.len && cfg->exclude_name_count < MAX_EXCLUDES; i++) {
                const char *s = json_as_str(ex_nm->u.arr.items[i], NULL);
                if (s && s[0]) {
                    copy_lower_trim(cfg->exclude_names[cfg->exclude_name_count], MAX_STR_SHORT, s);
                    if (cfg->exclude_names[cfg->exclude_name_count][0])
                        cfg->exclude_name_count++;
                }
            }
        }

        const json_val_t *hc = json_obj_get(root, "http");
        if (hc && hc->type == JSON_OBJ) {
            cfg->http.timeout_ms = json_as_int(json_obj_get(hc, "timeout_ms"), 400);
            if (cfg->http.timeout_ms < 50) cfg->http.timeout_ms = 50;
            cfg->http.verify_ssl = json_as_bool(json_obj_get(hc, "verify_ssl"), 1);
            parse_headers_obj(json_obj_get(hc, "headers"), cfg->http.headers, &cfg->http.header_count);
            parse_endpoint(json_obj_get(hc, "vol_up"), &cfg->http.vol_up);
            parse_endpoint(json_obj_get(hc, "vol_down"), &cfg->http.vol_down);
            parse_endpoint(json_obj_get(hc, "mute_toggle"), &cfg->http.mute_toggle);
            parse_endpoint(json_obj_get(hc, "mute_on"), &cfg->http.mute_on);
            parse_endpoint(json_obj_get(hc, "mute_off"), &cfg->http.mute_off);
            parse_endpoint(json_obj_get(hc, "status"), &cfg->http.status);
            copy_str(cfg->http.volume_regex, sizeof(cfg->http.volume_regex),
                     json_as_str(json_obj_get(hc, "volume_regex"), ""));
            copy_str(cfg->http.mute_regex, sizeof(cfg->http.mute_regex),
                     json_as_str(json_obj_get(hc, "mute_regex"), ""));
            copy_str(cfg->http.volume_json_path, sizeof(cfg->http.volume_json_path),
                     json_as_str(json_obj_get(hc, "volume_json_path"), ""));
            copy_str(cfg->http.mute_json_path, sizeof(cfg->http.mute_json_path),
                     json_as_str(json_obj_get(hc, "mute_json_path"), ""));
            cfg->http.volume_scale_milli = json_as_milli(json_obj_get(hc, "volume_scale"), 0);
            cfg->http.volume_max         = json_as_int(json_obj_get(hc, "volume_max"), 0);
        }

        const json_val_t *ec = json_obj_get(root, "exec");
        if (ec && ec->type == JSON_OBJ) {
            cfg->exec.timeout_ms = json_as_int(json_obj_get(ec, "timeout_ms"), 1000);
            if (cfg->exec.timeout_ms < 100) cfg->exec.timeout_ms = 100;
            const json_val_t *cmd = json_obj_get(ec, "command");
            if (cmd && cmd->type == JSON_STR && cmd->u.str[0]) {
                cfg->exec.argv[cfg->exec.argc++] = strdup(cmd->u.str);
            } else if (cmd && cmd->type == JSON_ARR) {
                for (size_t i = 0; i < cmd->u.arr.len && cfg->exec.argc < MAX_EXEC_ARGS - 2; i++) {
                    const char *a = json_as_str(cmd->u.arr.items[i], NULL);
                    if (a) cfg->exec.argv[cfg->exec.argc++] = strdup(a);
                }
            }
            copy_str(cfg->exec.volume_regex, sizeof(cfg->exec.volume_regex),
                     json_as_str(json_obj_get(ec, "volume_regex"), ""));
            copy_str(cfg->exec.mute_regex, sizeof(cfg->exec.mute_regex),
                     json_as_str(json_obj_get(ec, "mute_regex"), ""));
            copy_str(cfg->exec.volume_json_path, sizeof(cfg->exec.volume_json_path),
                     json_as_str(json_obj_get(ec, "volume_json_path"), ""));
            copy_str(cfg->exec.mute_json_path, sizeof(cfg->exec.mute_json_path),
                     json_as_str(json_obj_get(ec, "mute_json_path"), ""));
            cfg->exec.volume_scale_milli = json_as_milli(json_obj_get(ec, "volume_scale"), 0);
            cfg->exec.volume_max         = json_as_int(json_obj_get(ec, "volume_max"), 0);
        }

        json_free(root);
    } else if (explicit_path) {
        snprintf(err_buf, err_sz, "config file not found: %.200s", path);
        return -1;
    }

    /* Env & CLI overrides */
    const char *env_b = getenv("CEC_SHIELD_BACKEND");
    if (env_b && env_b[0]) {
        int b = parse_backend_name(env_b);
        if (b >= 0) cfg->backend = b;
    }
    if (cli_backend && cli_backend[0]) {
        int b = parse_backend_name(cli_backend);
        if (b >= 0) cfg->backend = b;
    }
    const char *env_hpd = getenv("CEC_SHIELD_AUTO_HPD_RECOVER");
    if (env_hpd && env_hpd[0]) {
        if (strcmp(env_hpd, "0") == 0 || strcasecmp(env_hpd, "false") == 0)
            cfg->auto_hpd_recover = 0;
        else if (strcmp(env_hpd, "1") == 0 || strcasecmp(env_hpd, "true") == 0)
            cfg->auto_hpd_recover = 1;
    }
    const char *env_v = getenv("CEC_SHIELD_VERBOSE");
    if (env_v && strcmp(env_v, "1") == 0) cfg->verbose = 1;
    if (cli_verbose) cfg->verbose = 1;

    add_csv_list(cfg->exclude_inputs, &cfg->exclude_input_count, getenv("CEC_SHIELD_EXCLUDE_INPUTS"));
    add_csv_list(cfg->exclude_names, &cfg->exclude_name_count, getenv("CEC_SHIELD_EXCLUDE_NAMES"));

    return 0;
}
