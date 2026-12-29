/* Local debug client for an authenticated SSH session. No direct hardware access. */
#include <stdio.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <poll.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

int main(int argc,char **argv) {
    char buf[4097];
    int code=argc==3 && !strcmp(argv[1],"code") && *argv[2] && strlen(argv[2])<=512;
    if ((argc==4 && !strcmp(argv[1],"edit")) || (argc==5 && !strcmp(argv[1],"block"))) {
        const char *request=argv[argc-1];
        if (argc==5 && (strlen(argv[3])>10 || strspn(argv[3],"abcdefghijklmnopqrstuvwxyz_")!=strlen(argv[3]))) return 2;
        struct stat st;
        char source[513];
        int input=open(argv[2],O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC|O_NOCTTY);
        if (input<0) { perror("original program"); return 1; }
        ssize_t n=fstat(input,&st)==0 && S_ISREG(st.st_mode) ? read(input,source,sizeof source) : -1;
        close(input);
        if (n<=0 || n!=st.st_size || n>512 || memchr(source,0,n) || !*request ||
            strlen(request)>448 || strpbrk(request,"\r\n")) {
            fprintf(stderr,"Invalid program or instruction\n"); return 2;
        }
        source[n]=0;
        snprintf(buf,sizeof buf,"%s%s Original Python:\n%s\nRequest: %s",
                 argc==4 ? "EDIT" : "PART ",argc==4 ? "" : argv[3],source,request);
        code=1;
    } else if (code) snprintf(buf,sizeof buf,"CODE %s",argv[2]);
    else if (argc==2 && !strcmp(argv[1],"status")) strcpy(buf,"WATCH");
    else if (argc==2 && !strcmp(argv[1],"stop")) strcpy(buf,"STOP");
    else if (argc==4 && !strcmp(argv[1],"form") &&
             (!strcmp(argv[2],"cpu") || !strcmp(argv[2],"sim")) && strlen(argv[3])<=50)
        snprintf(buf,sizeof buf,"FORM %s %s",argv[2],argv[3]);
    else if (argc==3 && (!strcmp(argv[1],"cpu") || !strcmp(argv[1],"sim")) &&
             strlen(argv[2])<=512)
        snprintf(buf,sizeof buf,"RULE %s %s",argv[1],argv[2]);
    else {
        fprintf(stderr,"pi3-rule status | stop | cpu 'on=55 off=50' | sim 'on=30 off=27' | code REQUEST | edit FILE REQUEST | block FILE EVENT REQUEST\n");
        return 2;
    }
    int fd=socket(AF_UNIX,SOCK_SEQPACKET,0);
    struct sockaddr_un a={.sun_family=AF_UNIX,.sun_path="/run/pi3-rule.sock"};
    if (fd<0 || connect(fd,(void *)&a,sizeof a)<0) { perror("pi3-rule");return 1; }
    for(int turn=0;turn<2;++turn) {
        if (send(fd,buf,strlen(buf),MSG_NOSIGNAL)!=(ssize_t)strlen(buf)) return 1;
        ssize_t n=recv(fd,buf,sizeof buf,MSG_TRUNC);
        if(n<=0 || n>4096)return 1;
        buf[n]=0;
        if (code) {
            if (strncmp(buf,"TEXT ",5)) { fprintf(stderr,"%s\n",buf); return 1; }
            return puts(buf+5)==EOF || fflush(stdout)==EOF;
        }
        puts(buf);fflush(stdout);
        if(strncmp(buf,"CONFIRM ",8))return strncmp(buf,"TEXT ",5)!=0;
        char key[64],answer[16];
        struct pollfd fds[2]={{fd,POLLIN,0},{STDIN_FILENO,POLLIN,0}};
        if(poll(fds,2,31000)<=0)return 1;
        if(fds[0].revents) {
            n=recv(fd,buf,sizeof buf-1,0);
            if(n>0){buf[n]=0;puts(buf);}
            return 1;
        }
        if(sscanf(buf+8,"%63s",key)!=1 || !fgets(answer,sizeof answer,stdin))return 1;
        answer[strcspn(answer,"\r\n")]=0;
        if(strcasecmp(answer,"YES") && strcasecmp(answer,"NO"))return 1;
        snprintf(buf,sizeof buf,"%s %s",!strcasecmp(answer,"YES")?"YES":"NO",key);
    }
    return 1;
}
