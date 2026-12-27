// Debug only. Keep firmware access private. Never accept paths or commands.
#include <sys/ioctl.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <sys/stat.h>
#define POLICY "/sys/devices/system/cpu/cpufreq/policy0/"
static unsigned property(int fd, unsigned tag, unsigned id) {
    _Alignas(16) uint32_t p[8]={32,0,tag,8,4,id,0,0};
    if(fd<0 || ioctl(fd,_IOWR(100,0,char *),p)<0 ||
       p[1]!=0x80000000u || p[4]!=0x80000008u || p[5]!=id) return 0;
    return p[6];
}
static int readint(const char *path) {
    FILE *f=fopen(path,"r");
    int n=-1;
    if(f){ if(fscanf(f,"%d",&n)!=1)n=-1; fclose(f); }
    return n;
}
int main(void) {
    int fw=open("/dev/vcio",O_RDWR);
    int request=open("/run/pi3-cap",O_CREAT|O_EXCL|O_RDWR,0600);
    if(request>=0 && fchown(request,504,504)) {close(request);request=-1;}
    for(unsigned i=0;;i++){
        struct timespec t;
        clock_gettime(CLOCK_BOOTTIME,&t);
        char b[5]={0};
        ssize_t n=pread(request,b,sizeof b,0);
        const char *cap=NULL;
        if(n==3 && b[1]=='0' && b[2]=='0'){
            if(b[0]=='6')cap="600000";
            if(b[0]=='9')cap="900000";
        }
        if(n==4 && b[0]=='1' && b[1]=='2' && b[2]=='0' && b[3]=='0')cap="1200000";
        if(cap && !ftruncate(request,0)){
            FILE *f=fopen(POLICY "scaling_max_freq","w");
            if(f){fprintf(f,"%s\n",cap);fclose(f);}
        }
        if(i==360 && !freopen("/run/live-clock.log","w",stdout))return 1;
        if(i>360 && (i-360)%2048==0){ rewind(stdout); if(ftruncate(1,0))return 1; }
        printf("t=%ld.%03ld measured_Hz=%u policy_kHz=%d cap_kHz=%d low=%d\n",
            (long)t.tv_sec,t.tv_nsec/1000000,property(fw,0x30047,3),
            readint(POLICY "cpuinfo_cur_freq"),readint(POLICY "scaling_max_freq"),
            readint("/sys/class/hwmon/hwmon0/in0_lcrit_alarm"));
        fflush(stdout);
        sleep(1);
    }
}
