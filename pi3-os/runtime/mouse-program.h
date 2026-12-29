/* Debug client only. Parse once; no interpreter, shell or device descriptors. */
enum { BUTTONS=sizeof buttons/sizeof *buttons, MAX_BRANCHES=4,
       WHEEL_UP=BUTTONS, WHEEL_DOWN, TICK, EVENTS };
enum assignment { NONE, DARK, LIGHT, FLIP, DISABLE, ENABLE, LONGER, SHORTER };
struct program {
    bool blink;
    enum assignment action[EVENTS][2];
};
struct variables { int numlock, timer, interval; };
static const char *event_label(int id) {
    static const char *const extra[]={"wheel_up","wheel_down","tick"};
    return id<BUTTONS ? buttons[id] : extra[id-BUTTONS];
}

static int event_id(const char *s,char delimiter,bool blink) {
    for (int i=0;i<(blink ? EVENTS : BUTTONS);i++) {
        if (blink && i>=2 && i<BUTTONS) continue;
        size_t n=strlen(event_label(i));
        if (!strncmp(s,event_label(i),n) && s[n]==delimiter) return i;
    }
    return -1;
}
static int button_id(const char *s,char delimiter) {
    return event_id(s,delimiter,false);
}
static bool parse_source(const char *s,struct program *p,bool blink) {
    static const char *const syntax[]={"","numlock = 0","numlock = 1","numlock = 1 - numlock",
                                      "timer = 0","timer = 1","interval += 100","interval -= 100"};
    int count=0;
    *p=(struct program){.blink=blink};
    while (*s) {
        if (count==(blink ? 5 : MAX_BRANCHES)) return false;
        if (!strncmp(s,"if ",3)) s+=3;
        else if (count && !strncmp(s,"elif ",5)) s+=5;
        else return false;
        int id=event_id(s,':',blink);
        if (id<0 || p->action[id][0]!=NONE) return false;
        s+=strlen(event_label(id))+1;
        if (*s++!='\n') return false;
        unsigned assigned=0;
        for (int i=0;i<(blink ? 2 : 1);i++) {
            if (strncmp(s,"    ",4)) return false;
            s+=4;
            size_t n=strcspn(s,"\n");
            int op=1, limit=blink ? SHORTER : LIGHT;
            while (op<=limit && (strlen(syntax[op])!=n || memcmp(s,syntax[op],n))) op++;
            if (op>limit) return false;
            unsigned target=op<=FLIP ? 1 : op<=ENABLE ? 2 : 4;
            if (assigned & target) return false;
            assigned|=target;
            p->action[id][i]=op;
            s+=n;
            if (*s) s++;
            if (*s!=' ') break;
        }
        count++;
    }
    return count>0;
}
static bool parse_program(const char *s,struct program *p) {
    return parse_source(s,p,false);
}
/* Execute only the assignments of this event. -1 leaves the LED untouched. */
static int step(const struct program *p,int id,struct variables *v) {
    int output=-1;
    for (int i=0;i<2;i++) {
        switch (p->action[id][i]) {
        case NONE: break;
        case DARK: output=v->numlock=0; break;
        case LIGHT: output=v->numlock=1; break;
        case FLIP: output=v->numlock=1-v->numlock; break;
        case DISABLE: v->timer=0; break;
        case ENABLE: v->timer=1; break;
        case LONGER: if (v->interval<1200) v->interval+=100; break;
        case SHORTER: if (v->interval>200) v->interval-=100; break;
        }
    }
    return output;
}
static int evaluate(const struct program *p,int button) {
    struct variables v={0};
    return step(p,button,&v);
}
/* Keep a counterexample per event. Prefer an interior interval over the
 * clamp boundaries so the requested change can be observed directly. */
struct failure {
    int count;
    struct variables input,actual,expected;
};
static const int blink_events[]={0,1,WHEEL_UP,WHEEL_DOWN,TICK};
static bool check_blink(const struct program *p,struct failure failed[EVENTS],FILE *log) {
    int pass=0,total=0;
    memset(failed,0,EVENTS*sizeof *failed);
    for (int led=0;led<=1;led++) for (int timer=0;timer<=1;timer++)
    for (int ms=200;ms<=1200;ms+=100) {
        struct variables expected[]={{1,1,ms},{0,0,ms},{led,timer,ms>200 ? ms-100 : ms},
                                     {led,timer,ms<1200 ? ms+100 : ms},{1-led,timer,ms}};
        for (size_t i=0;i<sizeof blink_events/sizeof *blink_events;i++) {
            int id=blink_events[i];
            struct variables v={led,timer,ms};
            step(p,id,&v);
            total++;
            if (v.numlock==expected[i].numlock && v.timer==expected[i].timer &&
                v.interval==expected[i].interval) pass++;
            else {
                struct failure *f=&failed[id];
                if (!f->count || (ms==500 && f->input.interval!=500)) {
                    f->input=(struct variables){led,timer,ms};
                    f->actual=v;
                    f->expected=expected[i];
                }
                f->count++;
            }
        }
    }
    for (int id=0;id<EVENTS;id++) if (failed[id].count) {
        const struct failure *f=&failed[id];
        fprintf(log,"FAIL event=%s cases=%d (numlock,timer,interval) input=%d,%d,%d "
                "actual=%d,%d,%d expected=%d,%d,%d\n",event_label(id),f->count,
                f->input.numlock,f->input.timer,f->input.interval,
                f->actual.numlock,f->actual.timer,f->actual.interval,
                f->expected.numlock,f->expected.timer,f->expected.interval);
    }
    fprintf(log,"Tests passed: %d/%d\n",pass,total);
    return pass==total;
}
static bool check_program(const struct program *p,int count,char **expected) {
    int wanted[BUTTONS];
    for (int i=0;i<BUTTONS;i++) wanted[i]=-1;
    if (count<1 || count>MAX_BRANCHES) return false;
    for (int i=0;i<count;i++) {
        int id=button_id(expected[i],'=');
        if (id<0 || wanted[id]>=0) return false;
        const char *v=expected[i]+strlen(buttons[id])+1;
        if (strcmp(v,"0") && strcmp(v,"1")) return false;
        wanted[id]=*v-'0';
    }
    int pass=0;
    for (int i=0;i<BUTTONS;i++) {
        int value=evaluate(p,i);
        if (value==wanted[i]) pass++;
        else printf("FAIL %s expected=%d actual=%d (-1 unchanged)\n",buttons[i],wanted[i],value);
    }
    printf("Tests passed: %d/%d\n",pass,BUTTONS);
    return pass==BUTTONS;
}
enum { SOURCE_SIZE=384 };
static bool read_program(const char *file,char source[SOURCE_SIZE]) {
    struct stat st;
    int fd=open(file,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK|O_NOCTTY);
    if (fd<0) { perror("program"); return false; }
    ssize_t n=fstat(fd,&st)==0 && S_ISREG(st.st_mode) ? read(fd,source,SOURCE_SIZE) : -1;
    close(fd);
    if (n<=0 || n!=st.st_size || n>=SOURCE_SIZE || memchr(source,0,n)) return false;
    source[n]=0;
    return true;
}
#include "mouse-repair.h"

static bool approve(const char *file,struct program *p,int count,char **expected) {
    char source[SOURCE_SIZE];
    if (!read_program(file,source)) return false;
    if (!(expected ? parse_program(source,p) : parse_source(source,p,true))) return false;
    if (expected) {
        printf("%s%s",source,source[strlen(source)-1]=='\n' ? "" : "\n");
        if (!check_program(p,count,expected)) return false;
    } else if (!repair_blink(source,p,request_block,stdout)) return false;
    puts("CONFIRM"); fflush(stdout);
    if (getchar()!='Y' || getchar()!='E' || getchar()!='S') return false;
    int c=getchar();
    return c=='\n' || (c==EOF && feof(stdin));
}

/* Binding an abstract Unix socket also holds the single-run lock. No path
 * in a writable directory, stale pid file or unlink on process death. */
static const struct sockaddr_un stop_addr={.sun_family=AF_UNIX,.sun_path="\0raspai.mouse.504"};
static bool debug_peer(int fd) {
    struct ucred cred;
    socklen_t len=sizeof cred;
    return !getsockopt(fd,SOL_SOCKET,SO_PEERCRED,&cred,&len) && cred.uid==504;
}
static bool receive_line(int fd,char *line,size_t size,int timeout) {
    struct pollfd p={fd,POLLIN,0};
    if (fd<0 || poll(&p,1,timeout)!=1) return false;
    ssize_t n=recv(fd,line,size,MSG_TRUNC|MSG_DONTWAIT);
    if (n<=0 || n>=(ssize_t)size || memchr(line,0,n)) return false;
    line[n]=0;
    if (!strncmp(line,"ERROR",5)) { fprintf(stderr,"%s\n",line); return false; }
    return true;
}
static int stop_program(void) {
    if (geteuid()!=504) return 1;
    int fd=socket(AF_UNIX,SOCK_SEQPACKET|SOCK_NONBLOCK|SOCK_CLOEXEC,0);
    char line[64];
    if (fd<0 || connect(fd,(const void *)&stop_addr,sizeof stop_addr) || !debug_peer(fd) ||
        !receive_line(fd,line,sizeof line,5000) || strcmp(line,"stopped and restored")) {
        fprintf(stderr,"No confirmed program stop\n"); return 1;
    }
    puts(line);
    return 0;
}
/* The service reads EVIOCGLED back before reporting a successful write. */
static int numlock(int value) {
    int fd=usb_command(LED_NUML,value<0 ? STATUS : value ? ON : OFF);
    char line[64];
    bool ok=receive_line(fd,line,sizeof line,1500);
    finish(&fd);
    if (!ok) return -1;
    if (!strcmp(line,"numlock=0")) return 0;
    if (!strcmp(line,"numlock=1")) return 1;
    return -1;
}
static int decode_event(const char *line,bool blink,unsigned *repeat) {
    *repeat=0;
    /* Only REL_WHEEL, never its high-resolution companion. */
    if (blink && !strncmp(line,"wheel=",6)) {
        char *end;
        long delta=strtol(line+6,&end,10);
        if (*end || !delta || delta<INT32_MIN || delta>INT32_MAX) return -1;
        *repeat=delta<0 ? -(int64_t)delta : delta;
        /* Ten steps span the entire allowed range; bound work per report. */
        if (*repeat>10) *repeat=10;
        return delta>0 ? WHEEL_UP : WHEEL_DOWN;
    }
    int id=button_id(line,'=');
    if (id<0 || (blink && id>=2) || strcmp(line+strlen(buttons[id]),"=1")) return -1;
    *repeat=1;
    return id;
}
static int64_t next_tick(int64_t due,int64_t now,int id,int prior_ms,const struct variables *v) {
    if (!v->timer) return 0;
    /* Restart from actual completion. Never replay overdue ticks in a burst. */
    if (!due || id==TICK || v->interval!=prior_ms) return now+v->interval;
    return due;
}
static bool play(const struct program *p,int listener,int input,int *peer,int initial) {
    int64_t start=now_ms(), until=start+240000, due=0;
    struct variables v={initial,0,500};
    unsigned repeat=0;
    int pending=-1;
    while (!stopping && now_ms()<until) {
        struct pollfd fds[]={{listener,POLLIN,0},{input,POLLIN,0}};
        int64_t wait=(due && due<until ? due : until)-now_ms();
        if (poll(fds,2,repeat || wait<0 ? 0 : wait>200 ? 200 : (int)wait)<0) {
            if (errno==EINTR) continue;
            return false;
        }
        if (fds[0].revents) {
            *peer=accept4(listener,NULL,NULL,SOCK_CLOEXEC|SOCK_NONBLOCK);
            if (*peer>=0 && debug_peer(*peer)) return true;
            finish(peer);
        }
        if (stopping || now_ms()>=until) break;
        if (fds[1].revents & (POLLHUP|POLLERR|POLLNVAL)) return false;
        int id;
        if (due && now_ms()>=due) id=TICK;
        else {
            if (!repeat) {
                char line[64];
                if (!fds[1].revents) continue;
                if (!receive_line(input,line,sizeof line,0)) return false;
                pending=decode_event(line,p->blink,&repeat);
                if (pending<0) continue;
            }
            id=pending;
            repeat--;
        }
        int prior_ms=v.interval;
        int value=step(p,id,&v);
        int actual=numlock(value);
        if (actual<0 || (value>=0 && actual!=value)) return false;
        v.numlock=actual;
        int64_t now=now_ms();
        due=next_tick(due,now,id,prior_ms,&v);
        if (p->blink) printf("%lldms event=%s numlock=%d timer=%d interval=%d\n",
                             (long long)(now-start),event_label(id),actual,v.timer,v.interval);
        else printf("%s=1 numlock=%d\n",event_label(id),actual);
        fflush(stdout);
    }
    return true;
}
static int run_program(const char *file,int count,char **expected) {
    struct program p;
    if (geteuid()!=504 || !approve(file,&p,count,expected)) {
        fprintf(stderr,"Program rejected or not approved\n"); return 1;
    }
    signal(SIGTERM,stop); signal(SIGINT,stop); signal(SIGHUP,stop); signal(SIGPIPE,stop);
    int listener=socket(AF_UNIX,SOCK_SEQPACKET|SOCK_NONBLOCK|SOCK_CLOEXEC,0);
    if (listener<0 || bind(listener,(const void *)&stop_addr,sizeof stop_addr) || listen(listener,2)) {
        perror("program lock"); return 1;
    }
    int input=usb_command(MOUSE,STATUS), peer=-1;
    char line[64];
    if (!receive_line(input,line,sizeof line,1500) || strcmp(line,"mouse ready")) {
        fprintf(stderr,"Mouse unavailable\n"); return 1;
    }
    int initial=numlock(-1);
    if (initial<0) { fprintf(stderr,"NumLock unavailable\n"); return 1; }
    printf("Running 240s initial numlock=%d\n",initial); fflush(stdout);
    bool ok=play(&p,listener,input,&peer,initial);
    close(input);
    bool restored=numlock(initial)==initial;
    if (peer>=0) reply(peer,restored ? "stopped and restored" : "ERROR restore failed");
    if (restored) printf("restored numlock=%d\n",initial);
    else fprintf(stderr,"ERROR restore failed\n");
    if (!ok) fprintf(stderr,"USB I/O interrupted\n");
    return ok && restored ? 0 : 1;
}
