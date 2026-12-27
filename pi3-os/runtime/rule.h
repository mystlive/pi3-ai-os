/* Strict whole-input recognizer shared by the supervisor and controller. */
#pragma once
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
struct rule { int on, off; bool sim; };

static inline bool take(const char **p,const char *word) {
    size_t n=strlen(word);
    if (strncmp(*p,word,n)) return false;
    *p+=n;
    return true;
}
static inline int degrees(const char **p) {
    if (**p<'0'||**p>'9') return -1;
    int n=*(*p)++-'0';
    if (n && **p>='0' && **p<='9') n=n*10+*(*p)++-'0';
    return n;
}
static inline bool clause(const char **p,struct rule *r,bool first) {
    int n=degrees(p);
    if (n<0 || !(take(p,"℃")||take(p,"度"))) return false;
    bool high=take(p,"以上");
    if (!high && !take(p,"以下")) return false;
    if (!(take(p,"で")||take(p,"なら"))) return false;
    take(p,"LEDを");
    if (high) {
        if (r->on>=0 || !(take(p,"点灯")||take(p,"オン"))) return false;
        r->on=n;
    } else {
        if (r->off>=0 || !(take(p,"消灯")||take(p,"オフ"))) return false;
        r->off=n;
    }
    if (first) take(p,"し");
    return true;
}
static inline bool parse_rule(const char *p,struct rule *r) {
    r->on=r->off=-1;
    r->sim=take(&p,"sim ");
    if (!r->sim && !take(&p,"cpu ")) return false;
    if (take(&p,"Turn the LED on at ")) {
        r->on=degrees(&p);
        if (!take(&p," C or above and off at ")) return false;
        r->off=degrees(&p);
        if (!take(&p," C or below")) return false;
    } else if (!strncmp(p,"on=",3)) {
        p+=3;
        r->on=degrees(&p);
        if (!take(&p," off=")) return false;
        r->off=degrees(&p);
    } else {
        if (take(&p,"CPU温度が") && r->sim) return false;
        take(&p,"仮想LEDを");
        if (!clause(&p,r,true) || !take(&p,"、") || !clause(&p,r,false)) return false;
    }
    return !*p && r->off>=0 && r->on>r->off;
}
static inline void rule_json(char *out,size_t size,const struct rule *r) {
    snprintf(out,size,"{\"on\":%d,\"off\":%d}",r->on,r->off);
}
static inline bool allowed_led(const char *text,bool on) {
    return !strcmp(text,on?"LEDを点灯":"LEDを消灯") ||
           !strcmp(text,on?"Turn the LED on":"Turn the LED off") ||
           !strcmp(text,on?"LED on":"LED off");
}
#define RULE_HELP "ERROR Specify both thresholds: sim on=30 off=27 or cpu on=30 off=27 (0..99 C, on > off)"
