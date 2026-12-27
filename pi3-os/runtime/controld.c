/* Pi 3 prototype: the only writable device here is an in-memory LED. */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#ifndef CPU_TEMP_PATH
#define CPU_TEMP_PATH "/sys/class/thermal/thermal_zone0/temp"
#endif

enum { CHANNEL = 3, MAX_PACKET = 4096 };
static bool led, requested;
static int64_t expires;

static int64_t now_ms(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t) < 0)
        _exit(1);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void reply(const char *text)
{
    size_t len = strlen(text);
    if (send(CHANNEL, text, len, MSG_NOSIGNAL | MSG_DONTWAIT) != (ssize_t)len)
        _exit(1);
}

/* Match only canonical grammar tokens, with optional JSON whitespace.
 * Do not strip spaces inside strings, concatenate atoms or accept suffixes. */
static bool matches(const char *p, const char *pattern)
{
    while (*pattern) {
        p += strspn(p, " \t\r\n");
        size_t n = 1;
        if (*pattern == '"')
            n = (size_t)(strchr(pattern + 1, '"') - pattern) + 1;
        else if (*pattern == 'f' || *pattern == 't')
            n = (*pattern == 't') ? 4 : 5;
        if (strncmp(p, pattern, n) != 0)
            return false;
        p += n;
        pattern += n;
    }
    return !p[strspn(p, " \t\r\n")];
}

static bool read_number(const char *path, long *out)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return false;
    char extra;
    bool valid = fscanf(f, "%ld %c", out, &extra) == 1;
    fclose(f);
    return valid;
}

static void temperature(bool probe)
{
    long t;
    if (!read_number(CPU_TEMP_PATH, &t) || t < -40000 || t > 150000) {
        reply("ERROR CPU temperature unavailable");
        return;
    }
    char buf[128];
    snprintf(buf, sizeof buf, "%s CPU %.1f C (uptime %lld s)",
             probe ? "TEMP" : "TEXT", t / 1000.0, (long long)(now_ms()/1000));
    reply(buf);
}

static void memory(void)
{
    FILE *f = fopen("/proc/meminfo", "r");
    char buf[128];
    unsigned long kb;
    if (f) {
        while (fgets(buf, sizeof buf, f)) {
            if (sscanf(buf, "MemAvailable: %lu kB", &kb) != 1)
                continue;
            fclose(f);
            snprintf(buf, sizeof buf, "TEXT MemAvailable %.1f MiB (uptime %lld s)",
                     kb / 1024.0, (long long)(now_ms()/1000));
            reply(buf);
            return;
        }
        fclose(f);
    }
    reply("ERROR MemAvailable unavailable");
}

/* rpi_volt reports the kernel's low voltage alarm, not a measured voltage. */
static void power(void)
{
    for (int i = 0; i < 32; i++) {
        char path[128], value[96];
        snprintf(path, sizeof path, "/sys/class/hwmon/hwmon%d/name", i);
        FILE *f = fopen(path, "r");
        if (!f)
            continue;
        bool found = fscanf(f, "%95s", value) == 1 && !strcmp(value, "rpi_volt");
        fclose(f);
        if (!found)
            continue;
        long alarm;
        snprintf(path, sizeof path, "/sys/class/hwmon/hwmon%d/in0_lcrit_alarm", i);
        if (read_number(path, &alarm) && (alarm == 0 || alarm == 1)) {
            snprintf(value, sizeof value, "TEXT Low voltage alarm %s (uptime %lld s)",
                     alarm ? "ON" : "OFF", (long long)(now_ms()/1000));
            reply(value);
            return;
        }
    }
    reply("ERROR Voltage alarm unavailable");
}

#include "automation.h"

static void handle(const char *msg)
{
    if (!strcmp(msg,"VIEW")) {status_rule(true);return;}
    if (!strcmp(msg,"STOP")) {
        halt_rule("stopped");
        reply("HALTED Virtual LED OFF; automation stopped");
        return;
    }
    if (!strcmp(msg, "RESET")) {
        pending_rule=false;
        expires = 0;  /* Keep the approved LED state across AI recovery. */
        return;
    }
    if (!strcmp(msg, "YES") || !strcmp(msg, "NO")) {
        bool valid = expires && now_ms() < expires;
        expires = 0;
        bool is_rule=pending_rule;
        pending_rule=false;
        if (!valid)
            reply("ERROR No active confirmation");
        else if (!strcmp(msg, "NO"))
            reply("TEXT Cancelled");
        else if (is_rule) activate_rule();
        else {
            led = requested;
            last_change=now_ms();
            reason="manual";
            reply(led ? "TEXT Virtual LED ON" : "TEXT Virtual LED OFF");
        }
        return;
    }
    expires = 0;
    pending_rule=false;
    if (!strncmp(msg,"PLAN ",5)) { propose_rule(msg+5); return; }
    if (!strcmp(msg,"WATCH")) { status_rule(false); return; }
    bool probe = !strncmp(msg, "CHECK ", 6);
    if (!probe && strncmp(msg, "OP ", 3)) {
        reply("ERROR Invalid control request");
        return;
    }
    const char *json = msg + (probe ? 6 : 3);
    if (matches(json, "{\"op\":\"read\",\"id\":\"cpu_temp\"}"))
        temperature(probe);
    else if (probe)
        reply("ERROR CPU probe mismatch");
    else if (matches(json, "{\"op\":\"read\",\"id\":\"mem_free\"}"))
        memory();
    else if (matches(json, "{\"op\":\"read\",\"id\":\"power\"}"))
        power();
    else if (matches(json, "{\"op\":\"set\",\"id\":\"led\",\"value\":true}") ||
             matches(json, "{\"op\":\"set\",\"id\":\"led\",\"value\":false}")) {
        if (automatic) { reply("ERROR Stop automatic control first"); return; }
        requested = strstr(json, "true") != NULL;
        expires = now_ms() + 30000;
        reply(requested ? "CONFIRM Virtual LED ON?" : "CONFIRM Virtual LED OFF?");
    } else if (matches(json, "{\"op\":\"unknown\"}"))
        reply("ERROR Unrecognized operation");
    else
        reply("ERROR Rejected control request");
}

int main(void)
{
    struct pollfd p = { .fd = CHANNEL, .events = POLLIN };
    for (;;) {
        due();
        int64_t now = now_ms();
        if (expires && now >= expires)
            expires = 0;
        int64_t wake=automatic?next_tick:expires;
        if (expires && expires<wake) wake=expires;
        int n = poll(&p, 1, wake ? (wake>now?(int)(wake-now):0) : -1);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 || (p.revents & (POLLERR | POLLHUP | POLLNVAL)))
            return 1;
        if (n == 0)
            continue;
        char msg[MAX_PACKET + 1];
        ssize_t len = recv(CHANNEL, msg, MAX_PACKET, MSG_TRUNC | MSG_DONTWAIT);
        if (len <= 0)
            return 1;
        if (len > MAX_PACKET || memchr(msg, 0, (size_t)len)) {
            expires = 0;
            reply("ERROR Invalid control packet");
            continue;
        }
        msg[len] = 0;
        handle(msg);
    }
}
