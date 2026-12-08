#define _POSIX_C_SOURCE 200809L

#include "cec_shield.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/stat.h>
#include <time.h>

static pthread_mutex_t g_log_mu = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_log_lvl = 1;

void shield_log_set_level(int level)
{
    __atomic_store_n(&g_log_lvl, level, __ATOMIC_RELEASE);
}

int shield_log_get_level(void)
{
    return __atomic_load_n(&g_log_lvl, __ATOMIC_ACQUIRE);
}

static void log_write_va(const char *fmt, va_list ap)
{
    char msg[512];
    vsnprintf(msg, sizeof(msg), fmt, ap);

    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    localtime_r(&ts.tv_sec, &tm);

    pthread_mutex_lock(&g_log_mu);
    struct stat st;
    if (stat(LOG_FILE, &st) == 0 && st.st_size >= 65536) {
        rename(LOG_FILE, LOG_FILE_1);
    }
    FILE *fp = fopen(LOG_FILE, "a");
    if (fp) {
        fprintf(fp, "%04d-%02d-%02d %02d:%02d:%02d.%03ld %s\n",
                tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                tm.tm_hour, tm.tm_min, tm.tm_sec, ts.tv_nsec / 1000000L, msg);
        fclose(fp);
    }
    pthread_mutex_unlock(&g_log_mu);
}

void shield_log(const char *fmt, ...)
{
    if (shield_log_get_level() <= 0)
        return;
    va_list ap;
    va_start(ap, fmt);
    log_write_va(fmt, ap);
    va_end(ap);
}

void shield_log_v(const char *fmt, ...)
{
    if (shield_log_get_level() < 2)
        return;
    va_list ap;
    va_start(ap, fmt);
    log_write_va(fmt, ap);
    va_end(ap);
}
