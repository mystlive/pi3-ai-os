/* Debug image only. The SSH account gets a small protocol, not an input fd. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

/* The Bootlin sysroot predates the high-resolution wheel input ABI. */
#ifndef REL_WHEEL_HI_RES
#define REL_WHEEL_HI_RES 0x0b
#endif
#ifndef REL_HWHEEL_HI_RES
#define REL_HWHEEL_HI_RES 0x0c
#endif

static const struct sockaddr_un address={.sun_family=AF_UNIX,.sun_path="/run/pi3-usb.sock"};
static const char *const lights[]={"numlock","capslock","scrolllock"};
static const char *const buttons[]={"left","right","middle","side","extra","forward","back","task"};
enum { MOUSE=3, STATUS=0, ON=1, OFF=2, PULSE=3 };
static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC,&t);
    return (int64_t)t.tv_sec*1000 + t.tv_nsec/1000000;
}
static bool bit(const unsigned char *mask, unsigned n) {
    return (mask[n/8] >> (n%8)) & 1;
}
static bool matches(int fd,unsigned kind) {
    struct input_id id;
    unsigned char key[(KEY_CNT+7)/8]={0}, rel[(REL_CNT+7)/8]={0}, led[(LED_CNT+7)/8]={0};
    if (ioctl(fd,EVIOCGID,&id)<0 || id.bustype!=BUS_USB ||
        ioctl(fd,EVIOCGBIT(EV_KEY,sizeof key),key)<0) return false;
    if (kind==MOUSE)
        return bit(key,BTN_LEFT) && ioctl(fd,EVIOCGBIT(EV_REL,sizeof rel),rel)>=0 &&
               bit(rel,REL_X) && bit(rel,REL_Y);
    bool keyboard=(bit(key,KEY_A) && bit(key,KEY_Z) && bit(key,KEY_ENTER)) ||
                  (bit(key,KEY_KP1) && bit(key,KEY_KP0) && bit(key,KEY_KPENTER));
    return keyboard && kind<MOUSE && ioctl(fd,EVIOCGBIT(EV_LED,sizeof led),led)>=0 && bit(led,kind);
}
/* Check the opened device itself on each request, even after replugging.
 * Never guess which keyboard to change if several support the requested LED. */
static int device(unsigned kind) {
    glob_t g={0};
    int found=-1;
    if (!glob("/dev/input/event[0-9]*",0,NULL,&g)) {
        for (size_t i=0;i<g.gl_pathc;i++) {
            int fd=open(g.gl_pathv[i],O_NONBLOCK|O_CLOEXEC|O_NOFOLLOW|
                        (kind==MOUSE ? O_RDONLY : O_WRONLY));
            if (fd<0) continue;
            if (!matches(fd,kind)) { close(fd); continue; }
            if (found>=0) { close(fd); close(found); found=-2; break; }
            found=fd;
        }
    }
    globfree(&g);
    return found;
}
static int led_state(int fd,unsigned code) {
    unsigned char mask[(LED_CNT+7)/8]={0};
    if (ioctl(fd,EVIOCGLED(sizeof mask),mask)<0) return -1;
    return bit(mask,code);
}
static bool set_led(int fd,unsigned code,int value) {
    struct input_event events[]={
        {.type=EV_LED,.code=code,.value=value},
        {.type=EV_SYN,.code=SYN_REPORT}
    };
    return write(fd,events,sizeof events)==sizeof events && led_state(fd,code)==value;
}
static bool reply(int peer,const char *msg) {
    return send(peer,msg,strlen(msg),MSG_DONTWAIT|MSG_NOSIGNAL)==(ssize_t)strlen(msg);
}
static void finish(int *fd) {
    if (*fd>=0) close(*fd);
    *fd=-1;
}
static int watcher=-1, mouse=-1, pulse_fd=-1, pulse_peer=-1;
static unsigned pulse_code;
static int original;
static int64_t restore_at;
static void restore(void) {
    bool ok=set_led(pulse_fd,pulse_code,original);
    reply(pulse_peer,ok ? "restored" : "ERROR LED restore failed");
    if (!ok) fprintf(stderr,"USB LED restore failed\n");
    finish(&pulse_fd);
    finish(&pulse_peer);
}
static void request(int peer) {
    struct ucred cred;
    socklen_t len=sizeof cred;
    unsigned char cmd[2];
    struct pollfd p={peer,POLLIN,0};
    if (getsockopt(peer,SOL_SOCKET,SO_PEERCRED,&cred,&len) || cred.uid!=504 ||
        poll(&p,1,250)!=1 || recv(peer,cmd,sizeof cmd,MSG_TRUNC)!=sizeof cmd ||
        cmd[0]>MOUSE || cmd[1]>PULSE || (cmd[0]==MOUSE && cmd[1]!=STATUS)) {
        close(peer); return;
    }
    unsigned kind=cmd[0], op=cmd[1];
    if ((kind==MOUSE && watcher>=0) || (kind!=MOUSE && pulse_fd>=0 && op!=STATUS)) {
        reply(peer,"ERROR USB busy"); close(peer); return;
    }
    int fd=device(kind);
    if (fd<0) {
        reply(peer,fd==-2 ? "ERROR multiple matching USB devices" : "ERROR no matching USB device");
    } else if (kind==MOUSE) {
        if (reply(peer,"mouse ready")) { watcher=peer; mouse=fd; return; }
    } else {
        int old=led_state(fd,kind);
        int value=(op==STATUS ? old : op==PULSE ? !old : op==ON);
        if (old<0) reply(peer,"ERROR LED read failed");
        else if (op!=STATUS && !set_led(fd,kind,value)) {
            reply(peer,set_led(fd,kind,old) ? "ERROR LED change failed" : "ERROR LED restore failed");
        } else {
            char line[64];
            snprintf(line,sizeof line,"%s=%d",lights[kind],value);
            reply(peer,line);
            if (op==PULSE) {
                pulse_fd=fd; pulse_peer=peer; pulse_code=kind; original=old;
                restore_at=now_ms()+2000;
                return;
            }
        }
    }
    finish(&fd);
    close(peer);
}
/* Only the named mouse events cross the socket, including for composite HID. */
static const char *event_name(unsigned type,unsigned code) {
    if (type==EV_KEY && code>=BTN_LEFT && code<=BTN_TASK) return buttons[code-BTN_LEFT];
    if (type==EV_REL) {
        switch (code) {
        case REL_X: return "dx";
        case REL_Y: return "dy";
        case REL_WHEEL: return "wheel";
        case REL_HWHEEL: return "hwheel";
        case REL_WHEEL_HI_RES: return "wheel_hi_res";
        case REL_HWHEEL_HI_RES: return "hwheel_hi_res";
        }
    }
    return NULL;
}
static bool stream(void) {
    struct input_event events[32];
    ssize_t size=read(mouse,events,sizeof events);
    if (size<0 && (errno==EAGAIN || errno==EINTR)) return true;
    if (size<=0 || size%sizeof events[0]) return false;
    for (size_t i=0;i<(size_t)size/sizeof events[0];i++) {
        struct input_event *e=&events[i];
        if (e->type==EV_SYN && e->code==SYN_DROPPED) {
            reply(watcher,"ERROR dropped mouse events"); return false;
        }
        const char *name=event_name(e->type,e->code);
        if (name) {
            char line[64];
            snprintf(line,sizeof line,"%s=%d",name,e->value);
            if (!reply(watcher,line)) return false;
        }
    }
    return true;
}
static volatile sig_atomic_t stopping;
static void stop(int sig) { (void)sig; stopping=1; }
static int serve(void) {
    if (geteuid()!=0) return 1;
    int listener=socket(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC,0);
    umask(0077);
    if (listener<0 || bind(listener,(const void *)&address,sizeof address) ||
        chown(address.sun_path,0,504) || chmod(address.sun_path,0660) || listen(listener,4)) {
        perror("pi3-usb"); return 1;
    }
    signal(SIGTERM,stop); signal(SIGINT,stop);
    while (!stopping) {
        struct pollfd p[]={{listener,POLLIN,0},{watcher,POLLIN,0},{mouse,POLLIN,0}};
        int64_t delay=pulse_fd<0 ? -1 : restore_at-now_ms();
        if (pulse_fd>=0 && delay<=0) { restore(); continue; }
        if (poll(p,3,(int)delay)<0) {
            if (errno==EINTR) continue;
            perror("poll"); break;
        }
        if (p[1].revents || (p[2].revents && !stream())) {
            finish(&mouse); finish(&watcher);
        }
        if (p[0].revents&POLLIN) {
            int fd=accept4(listener,NULL,NULL,SOCK_NONBLOCK|SOCK_CLOEXEC);
            if (fd>=0) request(fd);
        }
    }
    if (pulse_fd>=0) restore();
    unlink(address.sun_path);
    return 1;
}
static int usb_command(unsigned char kind,unsigned char op) {
    unsigned char cmd[]={kind,op};
    int fd=socket(AF_UNIX,SOCK_SEQPACKET|SOCK_NONBLOCK|SOCK_CLOEXEC,0);
    if (fd<0 || connect(fd,(const void *)&address,sizeof address) ||
        send(fd,cmd,sizeof cmd,MSG_NOSIGNAL)!=sizeof cmd) {
        perror("pi3-usb"); finish(&fd);
    }
    return fd;
}
#include "mouse-program.h"

int main(int argc,char **argv) {
    if (argc==2 && !strcmp(argv[1],"serve")) return serve();
    if (argc==2 && !strcmp(argv[1],"stop")) return stop_program();
    if (argc>=4 && !strcmp(argv[1],"run")) return run_program(argv[2],argc-3,argv+3);
    if (argc==3 && !strcmp(argv[1],"blink")) return run_program(argv[2],0,NULL);
    if (argc==3 && !strcmp(argv[1],"repair")) return repair_file(argv[2]);
    unsigned char cmd[2]={MOUSE,STATUS};
    int seconds=30;
    if ((argc==2 || argc==3) && !strcmp(argv[1],"mouse")) {
        if (argc==3) {
            char *end;
            long n=strtol(argv[2],&end,10);
            if (*end || n<1 || n>300) goto usage;
            seconds=(int)n;
        }
    } else if (argc==4 && !strcmp(argv[1],"led")) {
        for (unsigned i=0;i<MOUSE;i++) if (!strcmp(argv[2],lights[i])) cmd[0]=i;
        if (cmd[0]==MOUSE) goto usage;
        if (!strcmp(argv[3],"on")) cmd[1]=ON;
        else if (!strcmp(argv[3],"off")) cmd[1]=OFF;
        else if (!strcmp(argv[3],"pulse")) cmd[1]=PULSE;
        else if (strcmp(argv[3],"status")) goto usage;
    } else goto usage;
    int fd=usb_command(cmd[0],cmd[1]);
    if (fd<0) return 1;
    int64_t end=now_ms()+5000;
    bool ready=false;
    for (;;) {
        struct pollfd p={fd,POLLIN,0};
        int64_t left=end-now_ms();
        int n=left>0 ? poll(&p,1,(int)left) : 0;
        if (!n && ready) return 0;
        char buf[128];
        ssize_t bytes=n>0 ? recv(fd,buf,sizeof buf-1,0) : -1;
        if (bytes<=0) { fprintf(stderr,"USB disconnected or timed out\n"); return 1; }
        buf[bytes]=0;
        puts(buf); fflush(stdout);
        if (!strncmp(buf,"ERROR",5)) return 1;
        if (cmd[0]!=MOUSE) {
            if (cmd[1]!=PULSE || !strcmp(buf,"restored")) return 0;
        } else if (!ready) {
            ready=true;
            end=now_ms()+seconds*1000;
        }
    }
usage:
    fprintf(stderr,"pi3-usb mouse [1..300] | led numlock|capslock|scrolllock status|on|off|pulse\n"
                   "pi3-usb run FILE BUTTON=0|1 [...] | blink FILE | repair FILE | stop\n");
    return 2;
}
