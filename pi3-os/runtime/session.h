/* Supervisor-owned debug socket, one requester, one transient stop connection.
 * All approvals are tied to the originating fd plus a generation/request key. */
#include <sys/un.h>
#include "rule.h"
static int listener=-1, guest=-1, remote=-1, stop_peer=-1, viewer=-1;
static int64_t guest_until, view_until, stop_until;
static bool draining, stopping_rule;
static unsigned long long generation,request_id;
static char token[64], original[1024];

static bool send_peer(int fd,const char *s) {
    return send(fd,s,strlen(s),MSG_NOSIGNAL|MSG_DONTWAIT)==(ssize_t)strlen(s);
}
static void finish_peer(int *fd,const char *s) {
    if (*fd>=0) {
        if (s) send_peer(*fd,s);
        close(*fd); *fd=-1;
    }
}
static void diagnostic_socket(void) {
    if(!debug)return;
    struct sockaddr_un a={.sun_family=AF_UNIX,.sun_path="/run/pi3-rule.sock"};
    listener=socket(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC|SOCK_NONBLOCK,0);
    if(listener<0 || bind(listener,(void *)&a,sizeof a) ||
       chown(a.sun_path,0,504) || chmod(a.sun_path,0660) || listen(listener,4)) {
        finish_peer(&listener,NULL);
        event("Rule diagnostic unavailable");
    }
}
static void accept_peer(void) {
    int fd=accept4(listener,NULL,NULL,SOCK_CLOEXEC|SOCK_NONBLOCK);
    if(fd<0)return;
    struct ucred u;
    socklen_t len=sizeof u;
    if(getsockopt(fd,SOL_SOCKET,SO_PEERCRED,&u,&len) || u.uid!=504) {
        close(fd); return;
    }
    guest=fd;
    guest_until=now_ms()+2000;
}
static void cancel_peer(void) {
    finish_peer(&remote,NULL);
    post(CONTROL,"RESET");
    if(state==CONFIRM) { state=IDLE; deadline=0; }
    else if(state==RULE || state==CHAT || state==APPLY) draining=true;
}
static void stop_automation(int peer) {
    if(stopping_rule || !post(CONTROL,"STOP")) {
        if(peer>=0)finish_peer(&peer,"ERROR Stop unavailable");
        else post(UI,"ERROR Stop unavailable");
        return;
    }
    stop_until=now_ms()+5000;
    stop_peer=peer;
    stopping_rule=true;
    if(state==RULE || state==OP || state==CHAT || state==APPLY || state==CONFIRM) {
        if(remote>=0)finish_peer(&remote,"ERROR Cancelled by stop");
        else if(peer>=0)post(UI,"ERROR Cancelled by stop");
        if(state==CONFIRM){state=IDLE;deadline=0;}
        else draining=true;
    }
}
static void stopped(void) {
    if(!stopping_rule)return;
    stopping_rule=false;
    const char *result="TEXT Virtual LED OFF; automation stopped";
    if(stop_peer>=0)finish_peer(&stop_peer,result);
    else post(UI,result);
}
static void session_reset(void) {
    finish_peer(&remote,"ERROR Request invalidated");
    draining=false;
    ++generation;
}
static void remote_input(bool existing) {
    int fd=existing?remote:guest;
    char s[1025];
    ssize_t n=recv(fd,s,sizeof s,MSG_TRUNC|MSG_DONTWAIT);
    if(n<0 && (errno==EINTR || errno==EAGAIN))return;
    if(n<=0 || n>1024 || memchr(s,0,n)) {
        if(existing)cancel_peer();else finish_peer(&guest,NULL);
        return;
    }
    s[n]=0;
    if(existing) {
        if(state!=CONFIRM) {cancel_peer();return;}
        from_ui(s);
        return;
    }
    guest=-1;
    if(!strcmp(s,"STOP")) {stop_automation(fd);return;}
    if(!strcmp(s,"WATCH")) {
        if(viewer>=0 || !post(CONTROL,"VIEW")) {finish_peer(&fd,"ERROR Control unavailable");return;}
        viewer=fd; view_until=now_ms()+5000; return;
    }
    if(state!=IDLE || stopping_rule || remote>=0 || draining) {
        finish_peer(&fd,"ERROR Not ready or busy");return;
    }
    bool edit=(!strncmp(s,"EDIT ",5) || !strncmp(s,"PART ",5)) && s[5];
    if(!edit && strncmp(s,"RULE ",5) && strncmp(s,"FORM ",5) &&
       (strncmp(s,"CODE ",5) || !s[5] || n>517)) {
        finish_peer(&fd,"ERROR Unsupported");return;
    }
    remote=fd;
    from_ui(s);
}
