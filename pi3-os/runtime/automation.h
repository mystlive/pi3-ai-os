/* Private state of controld. No calls to the inference service. */
#include "rule.h"
static struct rule pending, running;
static bool pending_rule, automatic, preview;
static long reading;
static int64_t next_tick, sampled_at, last_change, worst_ms;
static unsigned ticks, missed;
static const char *reason="idle";

static bool measure(const struct rule *r,unsigned index,long *out) {
    if (r->sim) {
        long sequence[]={ (r->on-1)*1000L, r->on*1000L, (r->on+r->off)*500L,
                         r->off*1000L, (r->on+1)*1000L };
        *out=sequence[index%5];
        return true;
    }
    return read_number(CPU_TEMP_PATH,out) && *out>=-40000 && *out<=150000;
}
static bool transition(const struct rule *r,long t,bool previous) {
    if (t>=r->on*1000L) return true;
    if (t<=r->off*1000L) return false;
    return previous;
}
static void halt_rule(const char *why) {
    automatic=pending_rule=led=false;
    expires=next_tick=0;
    last_change=now_ms();
    reason=why;
}
static void due(void) {
    int64_t now=now_ms();
    if (!automatic || now<next_tick) return;
    int64_t late=now-next_tick;
    if (late>worst_ms) worst_ms=late;
    missed+=(unsigned)(late/1000);
    next_tick+=(late/1000+1)*1000;
    if ((ticks && now-sampled_at>=2000) || !measure(&running,ticks,&reading) ||
        now_ms()-now>=2000) {
        halt_rule("sensor-fault");
        return;
    }
    sampled_at=now;
    bool previous=led;
    led=transition(&running,reading,led);
    if (!ticks || led!=previous) {
        last_change=now;
        reason=led?"high":reading<=running.off*1000L?"low":"initial";
    }
    ++ticks;
}
static void status_rule(bool side) {
    char buf[512];
    long alarm=-1;
    if (!read_number("/sys/class/hwmon/hwmon0/in0_lcrit_alarm",&alarm)) alarm=-1;
    snprintf(buf,sizeof buf,
        "%s auto=%s virtualLED=%s source=%s on=%d off=%d last_mC=%ld at_ms=%lld reason=%s change_ms=%lld ticks=%u missed=%u max_late_ms=%lld low=%ld",
        side?"VIEW":"TEXT",automatic?"active":"stopped",led?"ON":"OFF",ticks?(running.sim?"sim":"cpu"):"none",
        running.on,running.off,reading,(long long)sampled_at,reason,(long long)last_change,
        ticks,missed,(long long)worst_ms,alarm);
    reply(buf);
}
static void propose_rule(const char *packet) {
    const char *sep=strchr(packet,' ');
    if (automatic) {reply("ERROR Stop automatic control first"); return;}
    if (!sep || !parse_rule(sep+1,&pending)) {reply(RULE_HELP); return;}
    char expected[40];
    rule_json(expected,sizeof expected,&pending);
    if ((size_t)(sep-packet)!=strlen(expected) || memcmp(expected,packet,strlen(expected))) {
        reply("ERROR Threshold mismatch; review both temperatures");
        return;
    }
    long t;
    if (!measure(&pending,0,&t)) {reply("ERROR Temperature unavailable"); return;}
    preview=transition(&pending,t,false);
    char buf[384];
    snprintf(buf,sizeof buf,
        "CONFIRM %s %.1f C -> virtual LED. ON >= %d C, OFF <= %d C, hold between. Start %s. 1s. Fault: OFF. RAM only. YES/NO within 30s",
        pending.sim?"Simulated cycle":"CPU",t/1000.,pending.on,pending.off,preview?"ON":"OFF");
    pending_rule=true;
    expires=now_ms()+30000;
    reply(buf);
}
static void activate_rule(void) {
    long t;
    if (!measure(&pending,0,&t) || transition(&pending,t,false)!=preview) {
        reply("ERROR Sensor changed. Review again"); return;
    }
    running=pending;
    ticks=missed=0;
    worst_ms=sampled_at=0;
    led=false;
    automatic=true;
    next_tick=now_ms();
    reading=t;
    sampled_at=last_change=next_tick;
    next_tick+=1000;
    ticks=1;
    led=preview;
    reason=led?"high":reading<=running.off*1000L?"low":"initial";
    status_rule(false);
}
