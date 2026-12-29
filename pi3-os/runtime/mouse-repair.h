/* Runs as the SSH user, before acquiring any USB capability. The only model
 * operation is PART. Treat the reply as untrusted source, never shell text. */
enum { REPAIR_TRIES=3, BLOCK_SIZE=128, QUERY_SIZE=1025 };
typedef bool (*block_writer)(const char *query,char *block);

static bool request_block(const char *query,char *block) {
    const struct sockaddr_un addr={.sun_family=AF_UNIX,.sun_path="/run/pi3-rule.sock"};
    int fd=socket(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC|SOCK_NONBLOCK,0);
    if (fd<0) return false;
    struct pollfd waiter={fd,POLLIN,0};
    char msg[BLOCK_SIZE+5];
    ssize_t n=-1;
    if (!connect(fd,(const void *)&addr,sizeof addr) &&
        send(fd,query,strlen(query),MSG_NOSIGNAL)==(ssize_t)strlen(query) &&
        poll(&waiter,1,120000)>0)
        n=recv(fd,msg,sizeof msg,MSG_TRUNC);
    close(fd);
    if (n<=5 || n>=(ssize_t)sizeof msg || memchr(msg,0,n) || memcmp(msg,"TEXT ",5))
        return false;
    memcpy(block,msg+5,n-5);
    block[n-5]=0;
    return true;
}

/* The report supplies the values, including the direction of a change.
 * Retries use different descriptions because decoding is deterministic. */
static void feedback(char *out,size_t size,int id,const struct failure *f,int attempt) {
    struct variables in=f->input,got=f->actual,want=f->expected;
    if (id==WHEEL_UP || id==WHEEL_DOWN) {
        int delta=want.interval-in.interval;
        if (attempt==1)
            snprintf(out,size,"Failed test: initial interval %d, actual %d, expected %d. "
                     "Only modify interval by %+d.",in.interval,got.interval,want.interval,delta);
        else if (attempt==2)
            snprintf(out,size,"Failed test: expected interval %d, got %d from %d. "
                     "Replace the old operation. The correct change is %+d ms.",
                     want.interval,got.interval,in.interval,delta);
        else
            snprintf(out,size,"Failed test for interval. Start: %d, actual: %d, expected: %d. "
                     "Only change interval. It must be %s than before.",
                     in.interval,got.interval,want.interval,delta<0 ? "smaller" : "larger");
    } else if (id==TICK) {
        const char *hint=attempt==1 ? "Invert the current numlock bit using subtraction." :
                         attempt==2 ? "Invert numlock using subtraction from 1." :
                                      "Invert numlock by subtracting the current LED state from 1.";
        snprintf(out,size,"Failed test: numlock %d became %d, expected %d. %s",
                 in.numlock,got.numlock,want.numlock,hint);
    } else if (attempt==1) {
        snprintf(out,size,"Test failed. Actual numlock %d, timer %d. Must turn numlock %s and %s "
                 "the timer. Expected numlock %d and timer %d.",got.numlock,got.timer,
                 want.numlock ? "on" : "off",want.timer ? "start" : "stop",want.numlock,want.timer);
    } else if (attempt==2) {
        snprintf(out,size,"Failed test. Got numlock %d, timer %d. Set numlock to %d and timer to %d.",
                 got.numlock,got.timer,want.numlock,want.timer);
    } else {
        snprintf(out,size,"Failed test: initial numlock %d, timer %d; actual numlock %d, timer %d. "
                 "Expected outputs: numlock %d, timer %d. Correct both outputs.",
                 in.numlock,in.timer,got.numlock,got.timer,want.numlock,want.timer);
    }
}

/* Locate a branch in a source already accepted by parse_source. Missing
 * events may be appended. Preserve the other branches byte for byte. */
static const char *branch_span(const char *source,int id,const char **end) {
    const char *s=source;
    while (*s) {
        const char *begin=s;
        int event=event_id(s+(*s=='i' ? 3 : 5),':',true);
        do {
            s+=strcspn(s,"\n");
            if (*s) s++;
        } while (*s==' ');
        if (event==id) { *end=s; return begin; }
    }
    *end=s;
    return s;
}

static bool single_branch(const char *block,int id) {
    struct program one;
    if (!parse_source(block,&one,true) || !one.action[id][0]) return false;
    for (int i=0;i<EVENTS;i++) if (i!=id && one.action[i][0]) return false;
    return true;
}

static bool repair_blink(char source[SOURCE_SIZE],struct program *p,block_writer generate,FILE *log) {
    struct failure failed[EVENTS];
    fprintf(log,"%s%s",source,source[strlen(source)-1]=='\n' ? "" : "\n");
    if (check_blink(p,failed,log)) return true;
    for (int id=0;id<EVENTS;id++) {
        if (!failed[id].count) continue;
        const char *end;
        const char *begin=branch_span(source,id,&end);
        const char *sep=begin>source && begin[-1]!='\n' ? "\n" : "";
        struct failure example=failed[id];
        char old[BLOCK_SIZE];
        if (end-begin>=(int)sizeof old) return false;
        snprintf(old,sizeof old,"%.*s",(int)(end-begin),begin);
        for (int attempt=1;attempt<=REPAIR_TRIES;attempt++) {
            char message[320],query[QUERY_SIZE],block[BLOCK_SIZE];
            feedback(message,sizeof message,id,&example,attempt);
            int n=snprintf(query,sizeof query,"PART %s Original Python:\n%s\nRequest: %s",
                           event_label(id),old,message);
            if (n<=0 || n>=(int)sizeof query) return false;
            fprintf(log,"Attempt %d/%d: %s\n",attempt,REPAIR_TRIES,query);
            fflush(log);
            if (!generate(query,block)) {
                fprintf(log,"Local AI unavailable or timed out\n");
                return false;
            }
            if (!single_branch(block,id)) {
                fprintf(log,"Rejected invalid or unrelated block\n");
                continue;
            }
            char candidate[SOURCE_SIZE];
            struct program next;
            n=snprintf(candidate,sizeof candidate,"%.*s%s%s%s%s",(int)(begin-source),source,
                       sep,block,block[strlen(block)-1]=='\n' ? "" : "\n",end);
            if (n<=0 || n>=(int)sizeof candidate || !parse_source(candidate,&next,true)) return false;
            fprintf(log,"AI candidate:\n%s%s",candidate,candidate[n-1]=='\n' ? "" : "\n");
            struct failure result[EVENTS];
            bool all=check_blink(&next,result,log);
            if (result[id].count) {
                /* Retry with the newly observed counterexample, retaining the
                 * previously accepted program as the base for every patch. */
                example=result[id];
                snprintf(old,sizeof old,"%s",block);
                continue;
            }
            strcpy(source,candidate);
            *p=next;
            if (all) return true;
            memcpy(failed,result,sizeof failed);
            break;
        }
        if (failed[id].count) {
            fprintf(log,"Repair limit reached for %s\n",event_label(id));
            return false;
        }
    }
    return false;
}

/* Inspection only. Publish a private path on stdout only after all tests
 * pass. Running that file later requires a fresh check and confirmation. */
static int repair_file(const char *file) {
    char source[SOURCE_SIZE],path[]="/tmp/repaired.XXXXXX";
    struct program p;
    if (geteuid()!=504 || !read_program(file,source) || !parse_source(source,&p,true)) {
        fprintf(stderr,"Invalid blink program\n");
        return 1;
    }
    if (!repair_blink(source,&p,request_block,stderr)) return 1;
    int fd=mkstemp(path);
    if (fd<0) { perror("repair file"); return 1; }
    bool ok=write(fd,source,strlen(source))==(ssize_t)strlen(source);
    if (close(fd) || !ok || puts(path)==EOF || fflush(stdout)==EOF) {
        unlink(path);
        return 1;
    }
    return 0;
}
