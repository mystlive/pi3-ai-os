/* Local UI only. The supervisor owns the connection on fd 3. */
#define _DEFAULT_SOURCE 1
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

enum { BUS = 3, MAX_PACKET = 4096, CELL = 16, PITCH = 20 };
enum state { STARTING, READY, WAITING, CONFIRMING };
static enum state state = STARTING;
static bool online, chat, rule_input, overflow;
static char token[64];
static char answer[MAX_PACKET + 1] = "OS起動中";
static char line[2049];
static size_t len;
static const char *const shortcuts[] = {
    "", "CPU温度を確認", "空きメモリを確認", "LEDを点灯", "LEDを消灯", "", "電源状態を確認"
};
static const char *const menu[] = {
    "1 CPU温度を確認   2 空きメモリを確認",
    "3 LEDを点灯       4 LEDを消灯",
    "5 自由質問        6 電源状態を確認",
    "7 自動制御  8 状態  9 停止  Ctrl+X 停止"
};

/* RGB565, RGB888 or XRGB8888. The framebuffer is the only pixel surface. */
static struct fb_var_screeninfo var;
static struct fb_fix_screeninfo fix;
static uint8_t *fb;
static int font = -1, cols, rows, x0, y0;
static unsigned bytespp;
static uint32_t bg, fg, accent, dim;
static uint32_t component(unsigned value, struct fb_bitfield field)
{
    if (!field.length || field.length > 8 || field.offset > 32 - field.length) return 0;
    return (value >> (8 - field.length)) << field.offset;
}

static uint32_t color(unsigned r, unsigned g, unsigned b)
{
    return component(r,var.red) | component(g,var.green) | component(b,var.blue) |
           component(255,var.transp);
}

static uint8_t *pixel(int x, int y)
{
    return fb + ((size_t)y + var.yoffset) * fix.line_length +
           ((size_t)x + var.xoffset) * bytespp;
}

static void clear_rect(int x, int y, int width, int height)
{
    for (int j=0; j<height; ++j) {
        uint8_t *p = pixel(x,y+j);
        for (int i=0; i<width; ++i, p+=bytespp) memcpy(p,&bg,bytespp);
    }
}

static void init_display(void)
{
    int dev = open("/dev/fb0", O_RDWR | O_CLOEXEC);
    if (dev < 0) return;
    struct stat info;
    font = open("/usr/share/ai/font.bin", O_RDONLY | O_CLOEXEC);
    if (font < 0 || fstat(font,&info) || info.st_size < 32*65536 ||
        ioctl(dev, FBIOGET_FSCREENINFO, &fix) || ioctl(dev, FBIOGET_VSCREENINFO, &var) ||
        fix.type != FB_TYPE_PACKED_PIXELS || fix.visual != FB_VISUAL_TRUECOLOR ||
        (var.bits_per_pixel != 16 && var.bits_per_pixel != 24 && var.bits_per_pixel != 32) ||
        var.xres < 640 || var.yres < 320 || var.xres > 8192 || var.yres > 8192 ||
        ((uint64_t)var.xres + var.xoffset) * (var.bits_per_pixel / 8) > fix.line_length ||
        ((uint64_t)var.yres + var.yoffset) * fix.line_length > fix.smem_len) goto done;
    void *surface = mmap(NULL,fix.smem_len,PROT_READ|PROT_WRITE,MAP_SHARED,dev,0);
    if (surface == MAP_FAILED) goto done;
    fb = surface;
    bytespp = var.bits_per_pixel / 8;
    cols = (int)var.xres / CELL - 2;
    rows = (int)var.yres / PITCH - 2;
    x0 = ((int)var.xres-cols*CELL)/2;
    y0 = ((int)var.yres-rows*PITCH)/2;
    bg=color(12,22,35); fg=color(234,241,248);
    accent=color(91,224,194); dim=color(167,189,213);
    clear_rect(0,0,(int)var.xres,(int)var.yres);
done:
    close(dev);
    if (!fb && font >= 0) { close(font); font=-1; }
}

/* Bounded glyph cache, 256 entries. */
static void glyph(int col, int row, unsigned code, uint32_t ink)
{
    static struct { unsigned code; uint8_t data[32]; } cache[256];
    if (code == ' ' || col<0 || col>=cols || row<0 || row>=rows) return;
    if (code > 65535) code = '?';
    unsigned slot = code % 256;
    uint8_t *bitmap = cache[slot].data;
    if (cache[slot].code != code) {
        if (pread(font,bitmap,32,(off_t)code*32) != 32) return;
        cache[slot].code=code;
    }
    for (int y=0; y<CELL; ++y) {
        uint8_t *p = pixel(x0+CELL*col,y0+PITCH*row+y);
        for (int x=0; x<CELL; ++x, p+=bytespp)
            if (bitmap[2*y+x/8] & (128U >> (x%8))) memcpy(p,&ink,bytespp);
    }
}

/* Do not forward terminal escapes or control codes from model replies. */
static unsigned decode(const char **s)
{
    unsigned c=(unsigned char)*(*s)++;
    if (c < 128) return c;
    if (c < 194 || c > 244) return '?';
    int n = c < 224 ? 1 : c < 240 ? 2 : 3;
    unsigned min = n==1 ? 128 : n==2 ? 2048 : 65536;
    c &= 0x7fU >> (n+1);
    while (n--) {
        unsigned next=(unsigned char)**s;
        if ((next&192)!=128) return '?';
        ++*s;
        c=(c<<6)|(next&63);
    }
    return c<min || c>0x10ffff || (c>=0xd800 && c<=0xdfff) ? '?' : c;
}

static void display(const char *s, int row, int end, uint32_t ink)
{
    int col=0;
    while (*s) {
        const char *start=s;
        unsigned c=decode(&s);
        if (c=='\n') {
            if (!fb) putchar('\n');
            ++row;
            col=0;
            continue;
        }
        if (c<32 || (c>=127 && c<=159) || (c>=0x202a && c<=0x202e) ||
            (c>=0x2066 && c<=0x2069)) c='?';
        if (!fb) {
            if (c=='?') putchar('?');
            else fwrite(start,1,(size_t)(s-start),stdout);
            continue;
        }
        if (col==cols) { ++row; col=0; }
        if (row>=end) break;
        glyph(col++,row,c,ink);
    }
}

static void input_prompt(void)
{
    const char *prefix=state==CONFIRMING ? "YES / NO > " : rule_input ? "条件 > " : chat ? "質問 > " : "操作 > ";
    char prompt[sizeof line+32];
    if (overflow) strcpy(prompt,"入力が長すぎます。Ctrl+Uで取消");
    else snprintf(prompt,sizeof prompt,"%s%s_",prefix,line);
    const char *visible=prompt;
    if (fb) {
        clear_rect(x0,y0+(rows-1)*PITCH,cols*CELL,PITCH);
        int count=0;
        for (const char *p=prompt; *p;) { decode(&p); ++count; }
        while (count-- > cols) decode(&visible);
    } else fputs("\r\033[2K",stdout);
    display(visible,rows-1,rows,accent);
    fflush(stdout);
}

static void redraw(void)
{
    if (fb) clear_rect(x0,y0,cols*CELL,rows*PITCH);
    else fputs("\n",stdout);
    display(online ? "Pi 3   AIシェル" : "Pi 3   OS起動中",0,1,accent);
    if (!fb) putchar('\n');
    if (online && state==READY) {
        for (int i=0;i<4;++i) {
            display(menu[i],i+2,i+3,dim);
            if (!fb) putchar('\n');
        }
    }
    display(answer,online && state==READY ? 6 : 2,rows-3,fg);
    if (!fb) putchar('\n');
    if (state==READY || state==CONFIRMING) {
        display(state==CONFIRMING ? "YESで実行、NOで取消。Enterで送信" :
                "Enter 送信    Ctrl+U 入力取消",rows-2,rows-1,dim);
        if (!fb) putchar('\n');
        input_prompt();
    }
    fflush(stdout);
}

static bool transmit(const char *packet)
{
    size_t n=strlen(packet);
    ssize_t sent;
    do sent=send(BUS,packet,n,MSG_NOSIGNAL); while (sent<0 && errno==EINTR);
    return sent==(ssize_t)n;
}

static void reset_line(void)
{
    len=0;
    line[0]=0;
    chat=rule_input=false;
    overflow=false;
}

static bool receive_event(void)
{
    char data[MAX_PACKET+1];
    ssize_t n=recv(BUS,data,MAX_PACKET,MSG_TRUNC);
    if (n<0 && errno==EINTR) return true;
    if (n<=0 || n>MAX_PACKET || memchr(data,0,(size_t)n)) return false;
    data[n]=0;
    reset_line();
    if (!strcmp(data,"PROBE")) {
        online=false;
        state=STARTING;
        strcpy(answer,"AIでCPU温度を確認しています");
        redraw();
        return transmit("OP CPU温度を確認");
    }
    char *body=strchr(data,' ');
    if (!body) return false;
    *body++=0;
    bool booted = !strcmp(data,"BOOTED");
    if (booted) { online=true; state=READY; }
    else if (!strcmp(data,"STATUS")) { online=false; state=STARTING; }
    else if (!strcmp(data,"CONFIRM") && online && state==WAITING) {
        char *space=strchr(body,' ');
        if (!space || space-body >= (int)sizeof token) return false;
        *space=0; strcpy(token,body); body=space+1;
        state=CONFIRMING;
    }
    else if (!strcmp(data,"ERROR") || !strcmp(data,"TEXT")) state=online ? READY : STARTING;
    else return false;
    memcpy(answer,body,strlen(body)+1);
    if (isatty(STDIN_FILENO)) tcflush(STDIN_FILENO,TCIFLUSH);
    redraw();
    if (booted) return isatty(STDIN_FILENO) && transmit("ACCEPTING");
    return true;
}

static bool submit(void)
{
    char packet[sizeof line+8];
    if (state==CONFIRMING) {
        if (!strcasecmp(line,"YES")) snprintf(packet,sizeof packet,"YES %s",token);
        else if (!strcasecmp(line,"NO")) snprintf(packet,sizeof packet,"NO %s",token);
        else { reset_line(); input_prompt(); return true; }
    } else {
        if (!len) return true;
        if (rule_input && !strncmp(line,"form ",5))
            snprintf(packet,sizeof packet,"FORM %s",line+5);
        else snprintf(packet,sizeof packet,"%s %s",rule_input?"RULE":chat?"CHAT":"OP",line);
    }
    reset_line();
    state=WAITING;
    strcpy(answer,"処理中");
    redraw();
    return transmit(packet);
}

static bool key(unsigned char ch)
{
    if (ch==21 || ch==3) reset_line();
    else if (overflow) return true;
    else if (ch=='\n' || ch=='\r') return submit();
    else if (ch==127 || ch==8) {
        if (len) {
            do --len; while (len && ((unsigned char)line[len]&192)==128);
            line[len]=0;
        }
    } else if (state==READY && !len && !chat && !rule_input && ch>='1' && ch<='9') {
        if(ch=='7') {
            rule_input=true;
            strcpy(answer,"仮想LED 例: sim on=30 off=27 / cpu on=55 off=50");
            redraw();return true;
        }
        if(ch=='8'||ch=='9') {
            reset_line();state=WAITING;
            strcpy(answer,"処理中");redraw();
            return transmit(ch=='8'?"WATCH":"STOP");
        }
        if (ch=='5') chat=true;
        else { strcpy(line,shortcuts[ch-'0']); len=strlen(line); }
    } else if (ch>=32) {
        if (len==sizeof line-1) overflow=true;
        else { line[len++]=(char)ch; line[len]=0; }
    } else return true;
    input_prompt();
    return true;
}

int main(void)
{
    struct termios saved;
    bool tty=tcgetattr(0,&saved)==0;
    if (tty) {
        struct termios mode=saved;
        mode.c_lflag &= ~(ICANON|ECHO|ISIG|IEXTEN);
        mode.c_iflag &= ~(IXON|IXOFF|ISTRIP);
        mode.c_cc[VMIN]=1;
        mode.c_cc[VTIME]=0;
        if (tcsetattr(0,TCSAFLUSH,&mode)) return 1;
    }
    init_display();
    redraw();
    struct pollfd fds[2]={{BUS,POLLIN,0},{STDIN_FILENO,POLLIN,0}};
    for (;;) {
        if (poll(fds,2,-1)<0) { if (errno==EINTR) continue; break; }
        if (fds[0].revents & POLLIN) {
            if (!receive_event()) break;
            continue;
        }
        if (fds[0].revents & (POLLNVAL|POLLERR|POLLHUP)) break;
        if (fds[1].revents) {
            unsigned char bytes[128];
            ssize_t n=read(0,bytes,sizeof bytes);
            if (n<0 && errno==EINTR) continue;
            if (n<=0) { fds[1].fd=-1; continue; }
            if (memchr(bytes,24,(size_t)n)) {
                reset_line();
                if (online) state=WAITING;
                if (!transmit("STOP")) goto stop;
                continue;
            }
            for (ssize_t i=0;i<n && (state==READY || state==CONFIRMING);++i)
                if (!key(bytes[i])) goto stop;
        }
    }
stop:
    if (tty) tcsetattr(0,TCSANOW,&saved);
    if (fb) { munmap(fb,fix.smem_len); close(font); }
    return 1;
}
