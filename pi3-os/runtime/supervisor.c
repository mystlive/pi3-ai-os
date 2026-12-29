/* BusyBox init launches this once. All session state belongs to the
 * supervisor; generated text never selects an executable or a pathname. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static bool quick;
static bool sampled_model_matches(void)
{
    int fd = open("/model/qwen.gguf", O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    int ref = open("/etc/model.sample", O_RDONLY|O_CLOEXEC);
    struct stat st;
    long long size;
    unsigned char a[4096], b[4096];
    if (fd < 0 || ref < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) ||
        read(ref, &size, sizeof size) != sizeof size || size < 12288 ||
        st.st_size != size) return false;
    off_t offsets[] = {0, size/2, size-4096};
    for (int i=0; i<3; ++i)
        if (pread(fd, a, sizeof a, offsets[i]) != sizeof a ||
            read(ref, b, sizeof b) != sizeof b || memcmp(a,b,sizeof a))
            return false;
    return read(ref, a, 1) == 0;
}

enum { AI, UI, CONTROL, HASH, CHILDREN };
enum { MAX_PACKET = 4096, BOOT_MS = 90000, INFERENCE_MS = 30000 };
static struct child {
    const char *path;
    uid_t user;
    int fd;
    pid_t pid;
} children[CHILDREN] = {
    [AI] = {"/usr/bin/aid", 501, -1, 0},
    [UI] = {"/usr/bin/ai-shell", 502, -1, 0},
    [CONTROL] = {"/usr/bin/controld", 503, -1, 0},
    [HASH] = {"/usr/bin/sha256sum", 501, -1, 0}
};

enum state {
    VERIFY, LOADING, REQUEST_PROBE, PROBING, SENSOR, TERMINAL,
    IDLE, OP, CHAT, RULE, APPLY, CONFIRM, STOPPING, MAINTENANCE
};
static enum state state;
static bool active, restarted;
static int64_t deadline;
static int boot_ms = BOOT_MS, inference_ms = INFERENCE_MS;
static bool debug;
static int log_fd = -1;
static size_t log_room = 128 * 1024;
static int64_t boot_start;
static unsigned probe_steps;

static const char *stage(void)
{
    static const char *const names[] = {
        [VERIFY] = "model verification", [LOADING] = "AI initialization",
        [REQUEST_PROBE] = "terminal probe request", [PROBING] = "AI boot probe",
        [SENSOR] = "temperature read", [TERMINAL] = "terminal readiness",
        [IDLE] = "ready", [OP] = "operation", [RULE] = "rule", [CHAT] = "chat",
        [APPLY] = "control", [CONFIRM] = "confirmation", [STOPPING] = "AI shutdown",
        [MAINTENANCE] = "maintenance"
    };
    return names[state];
}

static int64_t now_ms(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t) < 0)
        _exit(1);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void event(const char *what)
{
    long long ms = (long long)now_ms();
    fprintf(stderr, "[pi3 %lld ms] %s\n", ms, what);
    if (log_fd < 0)
        return;
    /* Only internal status messages. Never log an IPC packet or user text. */
    char line[512];
    int n = snprintf(line, sizeof line, "[pi3 %lld ms] %s\n", ms, what);
    if (n <= 0 || (size_t)n >= sizeof line || (size_t)n > log_room ||
        write(log_fd, line, (size_t)n) != n) {
        close(log_fd);
        log_fd = -1;
        return;
    }
    log_room -= (size_t)n;
}

static void debug_setup(void)
{
    debug = access("/etc/pi3-debug", F_OK) == 0;
    if (!debug)
        return;
    boot_ms = 300000;
    inference_ms = 90000;
    /* A read-only /run, a full tmpfs or an unexpected file must not block boot. */
    log_fd = open("/run/pi3.log", O_WRONLY | O_NONBLOCK | O_CREAT | O_NOFOLLOW |
                  O_CLOEXEC, 0644);
    if (log_fd >= 0) {
        struct stat st;
        if (fstat(log_fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_nlink != 1 ||
            st.st_uid != 0 || ftruncate(log_fd, 0) < 0 || fchmod(log_fd, 0644) < 0) {
            close(log_fd);
            log_fd = -1;
        }
    }
}

static void memory_sample(void)
{
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f)
        return;
    char line[128];
    unsigned long total = 0, avail = 0;
    while (fgets(line, sizeof line, f)) {
        if (sscanf(line, "MemTotal: %lu", &total) == 1)
            continue;
        if (sscanf(line, "MemAvailable: %lu", &avail) == 1)
            break;
    }
    fclose(f);
    if (total && avail) {
        snprintf(line, sizeof line, "MemTotal=%lu KiB MemAvailable=%lu KiB", total, avail);
        event(line);
    }
}

static void exec_child(int id, int fd, pid_t parent)
{
    const struct child *child = &children[id];
    sigset_t empty;
    sigemptyset(&empty);
    if (sigprocmask(SIG_SETMASK, &empty, NULL) < 0)
        _exit(126);
    if (id != HASH && (dup2(fd, 3) < 0 || fcntl(3, F_SETFD, 0) < 0))
        _exit(126);
#ifdef SYS_close_range
    if (syscall(SYS_close_range, id == HASH ? 3 : 4, ~0U, 0) < 0)
#endif
    {
        long maxfd = sysconf(_SC_OPEN_MAX);
        if (maxfd < 0)
            _exit(126);
        for (int i = (id == HASH ? 3 : 4); i < maxfd; i++)
            close(i);
    }
    if (id != UI) {
        int null = open("/dev/null", O_RDWR);
        if (null < 0 || dup2(null, 0) < 0 || dup2(null, 1) < 0)
            _exit(126);
        if (id == AI) {
            int log = open("/run/aid.log", O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
            if (debug && log >= 0 && fchown(log, 0, 504) == 0)
                (void)fchmod(log, 0640);
            if (dup2(log >= 0 ? log : null, 2) < 0)
                _exit(126);
            if (log >= 0)
                close(log);
            struct rlimit cap = {262144, 262144};
            if (setrlimit(RLIMIT_FSIZE, &cap) < 0)
                _exit(126);
            signal(SIGXFSZ, SIG_IGN);
        } else if (dup2(null, 2) < 0) {
            _exit(126);
        }
        close(null);
    }
    if (setgroups(0, NULL) < 0 || setgid(child->user) < 0 || setuid(child->user) < 0 ||
        prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0 ||
        prctl(PR_SET_PDEATHSIG, SIGKILL) < 0 || getppid() != parent)
        _exit(126);
    char *env[] = {"PATH=/usr/bin:/bin", "LANG=C.UTF-8", NULL};
    if (id == HASH) {
        // Runs in the unprivileged verifier child. All descriptors close on exit.
        if (quick) _exit(sampled_model_matches() ? 0 : 1);
        // Hint only. Still check every byte before launching aid.
        int fd = open("/model/qwen.gguf", O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            posix_fadvise(fd, 0, 2*1024*1024, POSIX_FADV_WILLNEED);
            close(fd);
        }
        execle(child->path, "sha256sum", "-c", "/etc/model.sha256", (char *)NULL, env);
    } else if (id == AI)
        execle(child->path, "aid", "/model/qwen.gguf", (char *)NULL, env);
    else
        execle(child->path, child->path, (char *)NULL, env);
    _exit(127);
}

static bool start(int id)
{
    int pair[2] = {-1, -1};
    if (children[id].pid)
        return false;
    if (id != HASH && socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) < 0)
        return false;
    pid_t parent = getpid(), pid = fork();
    if (!pid)
        exec_child(id, pair[1], parent);
    if (pair[1] >= 0)
        close(pair[1]);
    if (pid < 0) {
        if (pair[0] >= 0)
            close(pair[0]);
        return false;
    }
    children[id].fd = pair[0];
    children[id].pid = pid;
    return true;
}

static void release(int id)
{
    if (children[id].fd >= 0)
        close(children[id].fd);
    children[id].pid = 0;
    children[id].fd = -1;
}

static void stop(int id)
{
    pid_t pid = children[id].pid;
    if (pid > 0) {
        kill(pid, SIGKILL);
        while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
    }
    release(id);
}

static bool post(int id, const char *text)
{
    size_t n = strlen(text);
    return n && n <= MAX_PACKET && children[id].fd >= 0 &&
           send(children[id].fd, text, n, MSG_DONTWAIT | MSG_NOSIGNAL) == (ssize_t)n;
}

static void from_ui(const char *);
#include "session.h"

static void fail(const char *reason)
{
    char detail[256];
    if (debug) {
        snprintf(detail, sizeof detail, "%s [%s, +%lld ms]", reason, stage(),
                 (long long)(now_ms() - boot_start));
        reason = detail;
    }
    event(reason);
    session_reset();
    finish_peer(&viewer,"ERROR Control unavailable");
    finish_peer(&stop_peer,"ERROR Control unavailable");
    stopping_rule=false;
    state = MAINTENANCE;
    active = false;
    deadline = 0;
    stop(HASH);
    stop(AI);
    post(CONTROL, "RESET");
    post(UI, "STATUS Maintenance");
    post(UI, reason);
}

static void load_model(void)
{
    state = VERIFY;
    active = false;
    boot_start = now_ms();
    probe_steps = 0;
    deadline = boot_start + boot_ms;
    event("Checking model");
    if (!start(HASH))
        fail("ERROR Maintenance: cannot start model verification");
}

static void ai_failure(void)
{
    if (debug) {
        char line[128];
        snprintf(line, sizeof line, "AI failure during %s", stage());
        event(line);
    }
    if (!active || restarted) {
        fail("ERROR Maintenance: AI unavailable");
        return;
    }
    session_reset();
    restarted = true;
    post(UI, "STATUS AI restarting");
    stop(AI);
    if (!post(CONTROL, "RESET")) {
        fail("ERROR Maintenance: control unavailable");
        return;
    }
    load_model();
}

static void on_exit_child(int id, int status)
{
    if (debug) {
        char line[160];
        snprintf(line, sizeof line, "%s ended during %s: exit=%d signal=%d",
                 children[id].path, stage(), WIFEXITED(status) ? WEXITSTATUS(status) : -1,
                 WIFSIGNALED(status) ? WTERMSIG(status) : 0);
        event(line);
    }
    release(id);
    if (state == MAINTENANCE)
        return;
    if (id == HASH) {
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            fail("ERROR Maintenance: model missing or hash mismatch");
            return;
        }
        state = LOADING;
        event(quick ? "Model sample matched" : "Model verified");
        post(UI, "STATUS Loading AI");
        if (!start(AI))
            fail("ERROR Maintenance: cannot launch AI");
    } else if (id == AI) {
        ai_failure();
    } else {
        fail(id == UI ? "ERROR Maintenance: terminal stopped" :
                        "ERROR Maintenance: control stopped");
    }
}

static void idle(const char *response)
{
    state = IDLE;
    deadline = 0;
    if (remote>=0) finish_peer(&remote,response);
    else if (!post(UI, response))
        fail("ERROR Maintenance: terminal unavailable");
}

static void from_ui(const char *msg)
{
    if (state == TERMINAL) {
        if (strcmp(msg, "ACCEPTING")) {
            fail("ERROR Maintenance: terminal not ready");
            return;
        }
        active = true;
        if (debug)
            event("Terminal accepting input");
        state = IDLE;
        deadline = 0;
        event("OS ready");
    } else if (state == REQUEST_PROBE) {
        if (strcmp(msg, "OP CPU温度を確認") || !post(AI, "BOOT CPU温度を確認")) {
            fail("ERROR Maintenance: invalid boot probe");
            return;
        }
        state = PROBING;
        event("Boot probe submitted");
    } else if (state == CONFIRM) {
        bool yes=!strncmp(msg,"YES ",4) && !strcmp(msg+4,token);
        bool no=!strncmp(msg,"NO ",3) && !strcmp(msg+3,token);
        if ((!yes && !no) || now_ms() >= deadline) {
            post(CONTROL, "RESET");
            idle("ERROR Confirmation cancelled");
        } else if (post(CONTROL, yes?"YES":"NO")) {
            state = APPLY;
            deadline = now_ms() + 5000;
        } else {
            fail("ERROR Maintenance: control unavailable");
        }
    } else if (state == IDLE) {
        if(stopping_rule) { idle("ERROR Stopping"); return; }
        snprintf(token,sizeof token,"%llu-%llu",generation,++request_id);
        if (!strcmp(msg,"WATCH")) {
            state=APPLY; deadline=now_ms()+5000;
            if(!post(CONTROL,"WATCH")) fail("ERROR Maintenance: control unavailable");
            return;
        }
        if (!strncmp(msg,"FORM ",5)) {
            struct rule r;
            if(strlen(msg+5)>64 || !parse_rule(msg+5,&r) || strncmp(msg+9,"on=",3)) {
                idle(RULE_HELP);return;
            }
            char draft[48],packet[160];
            rule_json(draft,sizeof draft,&r);
            snprintf(packet,sizeof packet,"PLAN %s %.64s",draft,msg+5);
            state=APPLY;deadline=now_ms()+5000;
            if(!post(CONTROL,packet))fail("ERROR Maintenance: control unavailable");
            return;
        }
        if (!strncmp(msg,"RULE ",5)) {
            struct rule r;
            if(strlen(msg+5)>512 || !parse_rule(msg+5,&r)) {idle(RULE_HELP);return;}
            strcpy(original,msg+5);
            state=RULE;
            deadline=now_ms()+inference_ms;
            char query[600];
            snprintf(query,sizeof query,"RULE %s",msg+9);
            if(!post(AI,query))ai_failure();
            return;
        }
        if (!strncmp(msg, "OP ", 3) && msg[3]) {
            if (strlen(msg+3)>=sizeof original) {idle("ERROR Operation too long");return;}
            strcpy(original,msg+3);
            state = OP;
        }
        else if ((!strncmp(msg, "CHAT ", 5) ||
                  (debug && remote>=0 && (!strncmp(msg,"CODE ",5) ||
                    !strncmp(msg,"EDIT ",5) || !strncmp(msg,"PART ",5)))) && msg[5])
            state = CHAT;
        else {
            post(UI, "ERROR Invalid request");
            return;
        }
        deadline = now_ms() + inference_ms;
        if (!post(AI, msg))
            ai_failure();
    } else {
        post(UI, "ERROR Unavailable");
    }
}

static void from_ai(const char *msg)
{
    if (state == STOPPING)
        return;
    if (state == LOADING && !strcmp(msg, "READY")) {
        state = REQUEST_PROBE;
        event("AI initialized");
        if (!post(UI, "PROBE"))
            fail("ERROR Maintenance: probe unavailable");
        return;
    }
    if (!strcmp(msg, "PROGRESS")) {
        if (state == OP || state == CHAT || state == RULE)
            deadline = now_ms() + inference_ms;
        if (debug && state == PROBING) {
            char line[128];
            snprintf(line, sizeof line, "Boot probe PROGRESS %u (+%lld ms)", ++probe_steps,
                     (long long)(now_ms() - boot_start));
            event(line);
        }
        return;
    }
    if (draining && (state==RULE || state==OP || state==CHAT)) {
        draining=false;state=IDLE;deadline=0;return;
    }
    if (state==RULE && !strncmp(msg,"DRAFT ",6)) {
        struct rule r;
        char expected[40],packet[1100];
        if(!parse_rule(original,&r)) {idle(RULE_HELP);return;}
        rule_json(expected,sizeof expected,&r);
        if(strcmp(expected,msg+6)) {idle("ERROR AI mismatch. Re-enter as on=30 off=27 with your own temperatures");return;}
        snprintf(packet,sizeof packet,"PLAN %s %s",expected,original);
        state=APPLY;deadline=now_ms()+5000;
        if(!post(CONTROL,packet))fail("ERROR Maintenance: control unavailable");
        return;
    }
    if (state == PROBING || state == OP) {
        if (!strncmp(msg, "RESULT ", 7) && msg[7]) {
            bool probe = state == PROBING;
            if (!probe) {
                const char *j=msg+7;
                bool on=!strcmp(j,"{\"op\":\"set\",\"id\":\"led\",\"value\":true}");
                bool off=!strcmp(j,"{\"op\":\"set\",\"id\":\"led\",\"value\":false}");
                bool read_only=!strcmp(j,"{\"op\":\"read\",\"id\":\"cpu_temp\"}") ||
                     !strcmp(j,"{\"op\":\"read\",\"id\":\"mem_free\"}") ||
                     !strcmp(j,"{\"op\":\"read\",\"id\":\"power\"}") ||
                     !strcmp(j,"{\"op\":\"unknown\"}");
                if (!read_only && (!(on||off) || !allowed_led(original,on))) {
                    idle("ERROR No direct LED command. Use 7 for rules"); return;
                }
            }
            char packet[MAX_PACKET + 1];
            snprintf(packet, sizeof packet, "%s %s", probe ? "CHECK" : "OP", msg + 7);
            state = probe ? SENSOR : APPLY;
            if (debug && probe)
                event("Boot probe returned, checking CPU temperature");
            if (!probe)
                deadline = now_ms() + 5000;
            if (!post(CONTROL, packet))
                fail("ERROR Maintenance: control unavailable");
            return;
        }
    } else if (state == CHAT && !strncmp(msg, "TEXT ", 5) && msg[5]) {
        idle(msg);
        return;
    }
    if ((state == OP || state == CHAT || state == RULE) && !strncmp(msg, "ERROR ", 6))
        idle(msg);
    else if (!active)
        fail("ERROR Maintenance: AI initialization or probe failed");
    else
        ai_failure();
}

static void from_control(const char *msg)
{
    if (!strncmp(msg,"VIEW ",5)) {
        char out[520];
        snprintf(out,sizeof out,"TEXT %.510s",msg+5);
        finish_peer(&viewer,out);return;
    }
    if (!strncmp(msg,"HALTED ",7)) {stopped();return;}
    if (state==APPLY && draining) {
        draining=false;state=IDLE;deadline=0;return;
    }
    if (state == SENSOR) {
        if (strncmp(msg, "TEMP ", 5) || !msg[5] || strlen(msg + 5) > 128) {
            fail("ERROR Maintenance: CPU temperature probe failed");
            return;
        }
        char ok[160];
        snprintf(ok, sizeof ok, "BOOTED %.128s", msg + 5);
        event("CPU temperature verified via AI");
        if (debug) {
            double degrees;
            if (sscanf(msg, "TEMP CPU %lf", &degrees) == 1 &&
                degrees >= -40 && degrees <= 150) {
                char line[80];
                snprintf(line, sizeof line, "CPU temperature %.1f C", degrees);
                event(line);
            }
            event("Awaiting terminal readiness");
        }
        memory_sample();
        state = TERMINAL;
        if (!post(UI, ok))
            fail("ERROR Maintenance: terminal unavailable");
    } else if (state == APPLY) {
        if (!strncmp(msg, "CONFIRM ", 8)) {
            state = CONFIRM;
            deadline = now_ms() + 30000;
            char prompt[MAX_PACKET+1];
            snprintf(prompt,sizeof prompt,"CONFIRM %s %.3900s",token,msg+8);
            if(remote>=0) {
                if(!send_peer(remote,prompt)) cancel_peer();
            } else if (!post(UI, prompt))
                fail("ERROR Maintenance: terminal unavailable");
        } else if (!strncmp(msg, "TEXT ", 5) || !strncmp(msg, "ERROR ", 6)) {
            idle(msg);
        } else {
            fail("ERROR Maintenance: invalid control result");
        }
    }
}

static void timeout(void)
{
    if (debug) {
        char line[160];
        int limit = !active ? boot_ms : state == CONFIRM ? 30000 :
                    (state == OP || state == CHAT || state == RULE) ? inference_ms : 5000;
        snprintf(line, sizeof line, "Timeout during %s: elapsed=%lld ms limit=%d ms",
                 stage(), (long long)(now_ms() - deadline + limit), limit);
        event(line);
    }
    if (state == CONFIRM) {
        post(CONTROL, "RESET");
        idle("ERROR Confirmation expired");
    } else if (state == OP || state == CHAT || state == RULE) {
        state = STOPPING;
        deadline = now_ms() + 5000;
        if (children[AI].pid > 0)
            kill(children[AI].pid, SIGTERM);
    } else if (state == STOPPING) {
        ai_failure();
    } else {
        fail("ERROR Maintenance: boot or control timeout");
    }
}

static void receive_one(int id)
{
    char msg[MAX_PACKET + 1];
    ssize_t n = recv(children[id].fd, msg, MAX_PACKET, MSG_TRUNC | MSG_DONTWAIT);
    if (n < 0 && (errno == EAGAIN || errno == EINTR))
        return;
    if (n <= 0 || n > MAX_PACKET || memchr(msg, 0, (size_t)n)) {
        stop(id);
        if (id == AI)
            ai_failure();
        else
            fail("ERROR Maintenance: invalid IPC or disconnect");
        return;
    }
    msg[n] = 0;
    if (id == AI)
        from_ai(msg);
    else if (id == UI) {
        if(!strcmp(msg,"STOP")) stop_automation(-1);
        else if(remote>=0) post(UI,"ERROR SSH busy");
        else from_ui(msg);
    }
    else
        from_control(msg);
}

int main(void)
{
    debug_setup();
    /* Software emulation runs ARM instructions much slower than the Pi.
       This flag is only added to QEMU's copy of the boot arguments. */
    FILE *args = fopen("/proc/cmdline", "r");
    if (args) {
        char option[256];
        while (fscanf(args, "%255s", option) == 1) {
            if (!strncmp(option, "pi3.verify=", 11))
                quick = !strcmp(option, "pi3.verify=quick");
            if (!strcmp(option, "pi3.emulation=1")) {
                boot_ms = 900000;
                inference_ms = 300000;
                event("Emulation: extended timeouts");
            }
        }
        fclose(args);
    }
    if (debug) {
        char line[112];
        snprintf(line, sizeof line, "Diagnostic mode: boot=%d ms inference=%d ms",
                 boot_ms, inference_ms);
        event(line);
    }
    signal(SIGCHLD, SIG_DFL);
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGCHLD);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    if (sigprocmask(SIG_BLOCK, &mask, NULL) < 0)
        return 1;
    int signals = signalfd(-1, &mask, SFD_CLOEXEC);
    if (signals < 0)
        return 1;
    diagnostic_socket();
    memory_sample();
    load_model();
    if (!start(UI) || !start(CONTROL))
        fail("ERROR Maintenance: startup failed");
    else if (state == VERIFY)
        post(UI, "STATUS Checking model");
    else
        post(UI, "ERROR Maintenance: startup failed");

    for (;;) {
        struct pollfd p[CHILDREN + 4] = {{ .fd = signals, .events = POLLIN }};
        for (int i = 0; i < CHILDREN; i++) {
            p[i+1].fd = children[i].fd;
            p[i+1].events = POLLIN;
        }
        int64_t now = now_ms();
        if (deadline && now >= deadline) {
            timeout();
            continue;
        }
        if(guest>=0 && now>=guest_until)finish_peer(&guest,NULL);
        if(viewer>=0 && now>=view_until)finish_peer(&viewer,"ERROR Status timeout");
        if(stopping_rule && now>=stop_until) {
            stop(CONTROL);
            fail("ERROR Maintenance: stop timeout");continue;
        }
        int64_t wake=deadline;
        if(viewer>=0 && (!wake||view_until<wake))wake=view_until;
        if(stopping_rule && (!wake||stop_until<wake))wake=stop_until;
        if(guest>=0 && (!wake || guest_until<wake)) wake=guest_until;
        p[CHILDREN+1]=(struct pollfd){guest<0?listener:-1,POLLIN,0};
        p[CHILDREN+2]=(struct pollfd){guest,POLLIN,0};
        p[CHILDREN+3]=(struct pollfd){remote,POLLIN,0};
        int n = poll(p, CHILDREN + 4, wake ? (int)(wake - now) : -1);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return 1;
        }
        if (p[0].revents) {
            struct signalfd_siginfo info;
            if (read(signals, &info, sizeof info) != (ssize_t)sizeof info)
                return 1;
            if (info.ssi_signo != SIGCHLD) {
                for (int i = 0; i < CHILDREN; i++)
                    stop(i);
                return 0;
            }
            int status;
            pid_t pid;
            while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
                for (int i = 0; i < CHILDREN; i++)
                    if (children[i].pid == pid) {
                        on_exit_child(i, status);
                        break;
                    }
            }
            continue;
        }
        if(p[CHILDREN+3].revents) {remote_input(true);continue;}
        if(p[CHILDREN+2].revents) {remote_input(false);continue;}
        if(p[CHILDREN+1].revents) {accept_peer();continue;}
        /* A handler can close/reopen another descriptor. Refresh the set. */
        for (int i = 0; i < CHILDREN; i++) {
            if (p[i+1].revents) {
                receive_one(i);
                break;
            }
        }
    }
}
