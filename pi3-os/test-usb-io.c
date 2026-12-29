/* Exercise the actual service filters without opening any input devices. */
#define _GNU_SOURCE
#include <assert.h>
#include <sys/ioctl.h>
static int fake_ioctl(int, unsigned long, void *);
#define ioctl fake_ioctl
#define main pi3_usb_main
#include "runtime/pi3-usb.c"
#undef main
#undef ioctl

enum { KEYBOARD, POINTER, BLUETOOTH, MISSING };
static void enable(unsigned char *mask, unsigned code) {
    mask[code / 8] |= 1u << (code % 8);
}
static int fake_ioctl(int fd, unsigned long op, void *out) {
    if (fd == MISSING) return -1;
    if (op == EVIOCGID) {
        ((struct input_id *)out)->bustype = fd == BLUETOOTH ? BUS_BLUETOOTH : BUS_USB;
    } else if (op == EVIOCGBIT(EV_KEY, (KEY_CNT + 7) / 8)) {
        if (fd == POINTER) enable(out, BTN_LEFT);
        else {
            enable(out, KEY_A);
            enable(out, KEY_Z);
            enable(out, KEY_ENTER);
        }
    } else if (op == EVIOCGBIT(EV_REL, (REL_CNT + 7) / 8)) {
        enable(out, REL_X);
        enable(out, REL_Y);
    } else if (op == EVIOCGBIT(EV_LED, (LED_CNT + 7) / 8)) {
        /* A pointer advertising an LED must still be excluded. */
        enable(out, LED_NUML);
        enable(out, LED_SCROLLL);
    } else return -1;
    return 0;
}

static void expect_packet(int fd, const char *expected) {
    char buf[64];
    ssize_t n = recv(fd, buf, sizeof buf, MSG_DONTWAIT);
    assert(n == (ssize_t)strlen(expected) && !memcmp(buf, expected, n));
}

static const char *answers[8],*queries[8];
static int calls;
static bool simulate_model(const char *query,char *block) {
    assert(calls<8 && queries[calls] && strstr(query,queries[calls]));
    const char *answer=answers[calls++];
    if (!answer) return false;
    assert(strlen(answer)<BLOCK_SIZE);
    strcpy(block,answer);
    return true;
}
static void test_repair(void) {
    const char *wrong="if left:\n    numlock = 1\n    timer = 1\n"
                      "if right:\n    numlock = 0\n    timer = 0\n"
                      "if wheel_up:\n    interval += 100\n"
                      "if wheel_down:\n    interval += 100\n"
                      "if tick:\n    numlock = 1 - numlock\n";
    char src[SOURCE_SIZE],fixed[SOURCE_SIZE];
    struct program p;
    struct failure failures[EVENTS];
    FILE *log=tmpfile();
    assert(log);
    strcpy(src,wrong);
    assert(parse_source(src,&p,true) && !check_blink(&p,failures,log));
    assert(failures[WHEEL_UP].count==44 && failures[WHEEL_UP].input.interval==500);
    assert(failures[WHEEL_UP].actual.interval==600 && failures[WHEEL_UP].expected.interval==400);
    for (int i=0;i<EVENTS;i++) if (i!=WHEEL_UP) assert(!failures[i].count);
    const char *up="if wheel_up:\n    interval -= 100";
    const char *again="if wheel_up:\n    interval += 100";
    /* Reject an unrelated edit, then a valid block with the wrong behaviour.
     * The third request must reflect the second answer's own failed test. */
    calls=0;
    queries[0]="PART wheel_up Original Python:\nif wheel_up:\n    interval += 100\n\nRequest: Failed test: initial interval 500, actual 600, expected 400.";
    answers[0]="if wheel_up:\n    interval -= 100\nif tick:\n    numlock = 1";
    queries[1]="expected interval 400, got 600 from 500";
    answers[1]="if wheel_up:\n    numlock = 1";
    queries[2]="Start: 500, actual: 500, expected: 400";
    answers[2]=up;
    assert(repair_blink(src,&p,simulate_model,log) && calls==3);
    strcpy(fixed,wrong);
    *strchr(fixed,'+')='-';
    assert(!strcmp(src,fixed) && check_blink(&p,failures,log));
    /* A passing program needs no inference and must stay unchanged. */
    assert(repair_blink(src,&p,simulate_model,log) && calls==3 && !strcmp(src,fixed));
    calls=0;
    strcpy(src,wrong);
    assert(parse_source(src,&p,true));
    for (int i=0;i<REPAIR_TRIES;i++) {
        answers[i]=again;
        queries[i]="PART wheel_up ";
    }
    assert(!repair_blink(src,&p,simulate_model,log) && calls==REPAIR_TRIES && !strcmp(src,wrong));
    calls=0;
    answers[0]=NULL;
    assert(!repair_blink(src,&p,simulate_model,log) && calls==1 && !strcmp(src,wrong));
    /* Multiple failures, elif, no trailing newline, and a missing event. */
    strcpy(src,"if tick:\n    numlock = 0\nelif left:\n    numlock = 1\n    timer = 0\n"
               "elif right:\n    numlock = 0\n    timer = 0\nif wheel_up:\n    interval -= 100");
    assert(parse_source(src,&p,true));
    calls=0;
    queries[0]="PART left ";
    answers[0]="if left:\n    timer = 1\n    numlock = 1";
    queries[1]="actual 500, expected 600";
    answers[1]="if wheel_down:\n    interval += 100\n";
    queries[2]="PART tick ";
    answers[2]="if tick:\n    numlock = 1 - numlock";
    assert(repair_blink(src,&p,simulate_model,log) && calls==3);
    assert(strstr(src,"elif right:\n    numlock = 0\n    timer = 0\nif wheel_up:\n    interval -= 100\n"));
    assert(parse_source(src,&p,true) && check_blink(&p,failures,log));
    assert(!single_branch("if left:\n    numlock = 1",WHEEL_UP));
    assert(!single_branch("if wheel_up:\n    interval -= 100; exit()",WHEEL_UP));
    fclose(log);
    puts("USB repair tests passed");
}

static void test_blink(void) {
    const char *source="if wheel_up:\n    interval -= 100\n"
                       "elif right:\n    timer = 0\n    numlock = 0\n"
                       "if tick:\n    numlock = 1 - numlock\n"
                       "if wheel_down:\n    interval += 100\n"
                       "elif left:\n    numlock = 1\n    timer = 1\n";
    struct program p;
    assert(!parse_program(source,&p));
    struct failure failures[EVENTS];
    assert(parse_source(source,&p,true) && check_blink(&p,failures,stdout));
    unsigned n;
    assert(decode_event("wheel_hi_res=120",true,&n)<0 && !n);
    assert(decode_event("wheel=1",false,&n)<0 && !n);
    assert(decode_event("wheel=0",true,&n)<0 && !n);
    assert(decode_event("wheel=-3",true,&n)==WHEEL_DOWN && n==3);
    assert(decode_event("wheel=2",true,&n)==WHEEL_UP && n==2);
    assert(decode_event("wheel=-2147483648",true,&n)==WHEEL_DOWN && n==10);
    assert(decode_event("left=0",true,&n)<0 && !n);
    assert(decode_event("middle=1",true,&n)<0 && !n);
    assert(decode_event("left=1",true,&n)==0 && n==1);
    struct variables v={0,0,500};
    assert(step(&p,0,&v)==1 && v.timer);
    assert(next_tick(0,100,0,500,&v)==600);
    assert(step(&p,WHEEL_UP,&v)==-1 && v.interval==400);
    assert(next_tick(600,250,WHEEL_UP,500,&v)==650);
    assert(step(&p,TICK,&v)==0);
    assert(next_tick(600,1800,TICK,400,&v)==2200);
    assert(step(&p,1,&v)==0 && !v.timer);
    assert(next_tick(2200,1900,1,400,&v)==0);
    /* A different assignment is actually interpreted, then fails preflight. */
    assert(parse_source("if wheel_up:\n    interval += 100",&p,true));
    assert(step(&p,WHEEL_UP,&v)==-1 && v.interval==500 && !check_blink(&p,failures,stdout));
    assert(!parse_source("if left:\n    timer = 1\n    timer = 0",&p,true));
    assert(!parse_source("if left:\n    timer = 1\nif left:\n    numlock = 0",&p,true));
    assert(!parse_source("if right:\n    timer = 0\n    numlock = 0\n    interval += 100",&p,true));
    assert(!parse_source("if tick:\n    numlock = 1 - numlock\n\n",&p,true));
    assert(!parse_source("if tick:\n    numlock = 1; exit()",&p,true));
    assert(!parse_source("if wheel_down:\n    interval += 200",&p,true));
    assert(!parse_source("if middle:\n    timer = 1",&p,true));
}

int main(void) {
    test_blink();
    test_repair();
    struct program program;
    char *expected[]={"middle=0","side=1"};
    assert(parse_program("if side:\n    numlock = 1\nelif middle:\n    numlock = 0\n",&program));
    assert(check_program(&program,2,expected));
    assert(evaluate(&program,button_id("side",0))==1);
    assert(evaluate(&program,button_id("middle",0))==0);
    assert(evaluate(&program,button_id("extra",0))==-1);
    assert(parse_program("if middle:\n    numlock = 1",&program));
    assert(!check_program(&program,2,expected));
    assert(!parse_program("if side:\n    numlock = 1\nif side:\n    numlock = 0",&program));
    assert(!parse_program("if side:\n    numlock = 1\nprint(1)",&program));
    assert(!parse_program("if middle:\n    numlock = 2",&program));
    assert(!parse_program("if other:\n    numlock = 1",&program));
    assert(!parse_program("elif left:\n    numlock = 1",&program));
    assert(!parse_program("",&program));
    assert(matches(KEYBOARD, LED_NUML) && matches(KEYBOARD, LED_SCROLLL));
    assert(!matches(KEYBOARD, LED_CAPSL) && !matches(KEYBOARD, MOUSE));
    assert(matches(POINTER, MOUSE) && !matches(POINTER, LED_NUML));
    assert(!matches(BLUETOOTH, LED_NUML) && !matches(MISSING, LED_NUML));

    int input[2], output[2];
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, input) == 0);
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, output) == 0);
    mouse = input[0];
    watcher = output[0];
    struct input_event events[] = {
        {.type=EV_KEY, .code=KEY_A, .value=1},
        {.type=EV_KEY, .code=BTN_LEFT, .value=1},
        {.type=EV_MSC, .code=MSC_SCAN, .value=42},
        {.type=EV_REL, .code=REL_WHEEL, .value=-1},
        {.type=EV_REL, .code=0x0b, .value=-120},
        {.type=EV_REL, .code=0x0c, .value=60},
        {.type=EV_SYN, .code=SYN_REPORT},
    };
    assert(write(input[1], events, sizeof events) == sizeof events);
    assert(stream());
    expect_packet(output[1], "left=1");
    expect_packet(output[1], "wheel=-1");
    expect_packet(output[1], "wheel_hi_res=-120");
    expect_packet(output[1], "hwheel_hi_res=60");
    struct input_event dropped = {.type=EV_SYN, .code=SYN_DROPPED};
    assert(write(input[1], &dropped, sizeof dropped) == sizeof dropped);
    assert(!stream());
    expect_packet(output[1], "ERROR dropped mouse events");
    for (int i=0; i<2; i++) { close(input[i]); close(output[i]); }
    puts("USB I/O filter tests passed");
}
