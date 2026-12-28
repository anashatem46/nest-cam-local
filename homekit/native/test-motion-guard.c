// Unit tests for motion_filter.h and resource_guard.h (compiled with -Wall -Wextra -Werror + ASan/UBSan).
#include "motion_filter.h"
#include "relay.h"
#include "resource_guard.h"

#include <arpa/inet.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void write_file_str(const char *path, const char *s) {
    FILE *f = fopen(path, "w");
    assert(f != NULL);
    assert(fputs(s, f) >= 0);
    assert(fclose(f) == 0);
}

static void test_motion_parse_and_nv(void) {
    bool active = false;
    assert(motion_parse("0 1073746206\n", 13, &active) && !active);
    assert(motion_parse("1 1798490000\n", 13, &active) && active);
    assert(motion_parse("1 1798490000000\n", 16, &active) && active);
    assert(!motion_parse("2 1073746206\n", 13, &active));
    assert(!motion_parse("1 -5\n", 5, &active));
    assert(!motion_parse("bad-line\n", 9, &active));
    assert(!motion_parse("1 123", 5, &active));

    bool night = false;
    const char *nv_day = "mode=auto state=day ir_pwm=0 luma=112 shutter=8533333\n";
    const char *nv_night = "mode=auto state=night ir_pwm=250 luma=95 shutter=34133333\n";
    assert(motion_parse_nv_status(nv_day, strlen(nv_day), &night) && !night);
    assert(motion_parse_nv_status(nv_night, strlen(nv_night), &night) && night);
    assert(!motion_parse_nv_status("mode=auto luma=100\n", 19, &night));
    printf("[PASS] 1. motion_parse (2004/2026/64-bit epochs + negative) and night_vision status parser\n");
}

static void test_motion_filter_debounce_hold_cooldown(void) {
    motion_filter_t f;
    motion_filter_cfg_t cfg = {
        .debounce_ms = 250,
        .hold_ms = 5000,
        .cooldown_ms = 15000,
        .ir_suppress_ms = 3000,
        .clear_stale_ms = 3000,
        .fault_ms = 5000,
    };
    motion_filter_init(&f, &cfg);

    // Initial valid idle reading -> sensor becomes active, no motion
    motion_filter_step_t r = motion_filter_step(&f, true, false, 1000);
    assert(!r.motion_changed && r.active_changed && !r.fault_changed);
    assert(f.sensor_active && !f.sensor_fault && !f.reported_active);

    // Brief 100ms glitch (< 250ms debounce) -> must NOT trigger
    r = motion_filter_step(&f, true, true, 2000);
    assert(!r.motion_changed && !f.reported_active);
    r = motion_filter_step(&f, true, false, 2100);
    assert(!r.motion_changed && !f.reported_active);

    // Sustained motion >= 250ms -> triggers at t=3250
    r = motion_filter_step(&f, true, true, 3000);
    assert(!r.motion_changed && !f.reported_active);
    r = motion_filter_step(&f, true, true, 3250);
    assert(r.motion_changed && f.reported_active && f.triggers == 1);

    // Raw drops to 0 at t=3500, then returns at t=6000 (< 5000ms hold): stays true, ZERO spam
    r = motion_filter_step(&f, true, false, 3500);
    assert(!r.motion_changed && f.reported_active);
    r = motion_filter_step(&f, true, false, 5500);
    assert(!r.motion_changed && f.reported_active);
    r = motion_filter_step(&f, true, true, 6000);
    assert(!r.motion_changed && f.reported_active && f.triggers == 1);

    // Raw stops at t=6250 -> holds until t=11000 (5000ms after last raw_active at t=6000)
    r = motion_filter_step(&f, true, false, 10999);
    assert(!r.motion_changed && f.reported_active);
    r = motion_filter_step(&f, true, false, 11000);
    assert(r.motion_changed && !f.reported_active);

    // New motion at t=12000..13000 is within 15000ms cooldown from t=3250 (expires t=18250) -> suppressed!
    r = motion_filter_step(&f, true, true, 12000);
    assert(!r.motion_changed && !f.reported_active);
    r = motion_filter_step(&f, true, true, 12500);
    assert(!r.motion_changed && !f.reported_active && f.suppressed_cooldown >= 1);
    r = motion_filter_step(&f, true, false, 13000);
    assert(!r.motion_changed && !f.reported_active);

    // After cooldown expires (t=18300..18600), new motion triggers cleanly!
    r = motion_filter_step(&f, true, true, 18300);
    assert(!r.motion_changed && !f.reported_active);
    r = motion_filter_step(&f, true, true, 18600);
    assert(r.motion_changed && f.reported_active && f.triggers == 2);
    printf("[PASS] 2. motion_filter debounce, retriggerable hold, and cooldown spam prevention\n");
}

static void test_motion_filter_ir_and_restart_recovery(void) {
    motion_filter_t f;
    motion_filter_cfg_t cfg = {
        .debounce_ms = 0,
        .hold_ms = 0,
        .cooldown_ms = 0,
        .ir_suppress_ms = 3000,
        .clear_stale_ms = 3000,
        .fault_ms = 5000,
    };
    motion_filter_init(&f, &cfg);

    // Day baseline
    motion_filter_observe_nv(&f, true, false, 1000);
    motion_filter_step(&f, true, false, 1000);

    // Day -> Night transition at t=2000 arms 3000ms IR suppression (until t=5000)
    motion_filter_observe_nv(&f, true, true, 2000);
    motion_filter_step_t r = motion_filter_step(&f, true, true, 2500);
    assert(!r.motion_changed && !f.reported_active && f.suppressed_ir == 1);
    r = motion_filter_step(&f, true, true, 4900);
    assert(!r.motion_changed && !f.reported_active && f.suppressed_ir == 2);

    // After IR settle (t=5100), real night motion triggers cleanly
    r = motion_filter_step(&f, true, true, 5100);
    assert(r.motion_changed && f.reported_active && f.triggers == 1);

    // Simulate nest_rtsp crash/restart unlinking /tmp/nest_motion.state at t=6000
    r = motion_filter_step(&f, false, false, 6000);
    assert(!r.motion_changed && f.reported_active && !f.sensor_fault);
    r = motion_filter_step(&f, false, false, 9000); // +3000ms -> clears stuck true!
    assert(r.motion_changed && !f.reported_active && f.cleared_stale == 1);
    assert(!f.sensor_fault);
    r = motion_filter_step(&f, false, false, 11000); // +5000ms -> marks StatusActive=false, StatusFault=1
    assert(r.active_changed && r.fault_changed && !f.sensor_active && f.sensor_fault);

    // nest_rtsp recovers and publishes valid idle state at t=12000 -> auto-recovers!
    r = motion_filter_step(&f, true, false, 12000);
    assert(r.active_changed && r.fault_changed && f.sensor_active && !f.sensor_fault);
    // Subsequent motion works immediately
    r = motion_filter_step(&f, true, true, 12500);
    assert(r.motion_changed && f.reported_active && f.triggers == 2);
    printf("[PASS] 3. motion_filter IR day/night suppression and nest_rtsp restart/fault recovery\n");
}

static void test_resource_guard_dvr_protection(void) {
    char tmpdir[] = "/tmp/nest-rg-test-XXXXXX";
    assert(mkdtemp(tmpdir) != NULL);
    char netdir[256], selfdir[256], p_stat[256], p_mem[256], p_self[256], p_tcp[256];
    snprintf(netdir, sizeof netdir, "%s/net", tmpdir);
    snprintf(selfdir, sizeof selfdir, "%s/self", tmpdir);
    assert(mkdir(netdir, 0700) == 0 && mkdir(selfdir, 0700) == 0);
    snprintf(p_stat, sizeof p_stat, "%s/stat", tmpdir);
    snprintf(p_mem, sizeof p_mem, "%s/meminfo", tmpdir);
    snprintf(p_self, sizeof p_self, "%s/status", selfdir);
    snprintf(p_tcp, sizeof p_tcp, "%s/tcp", netdir);

    struct in_addr dvr_ip;
    assert(inet_pton(AF_INET, "192.0.2.11", &dvr_ip) == 1);
    resource_guard_t rg;
    resource_guard_init(&rg, NULL, tmpdir, true, dvr_ip);
    assert(strcmp(rg.dvr_hex_ip, "0B0200C0") == 0);

    // Baseline tick 0 (t=5000): 100 busy, 900 idle
    write_file_str(p_stat, "cpu  100 0 0 900 0 0 0\n");
    write_file_str(p_mem, "MemTotal: 135292 kB\nMemFree: 100000 kB\n");
    write_file_str(p_self, "Name:\tnest-hap-cam\nVmRSS:\t2048 kB\n");
    write_file_str(p_tcp,
        "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt uid timeout inode\n"
        "   0: 0A0200C0:022A 0B0200C0:C123 01 00001000:00000000 00:00000000 00000000 0 0 1\n");
    rg_decision_t d = resource_guard_tick(&rg, 5000);
    assert(d.sampled && !d.level_changed && d.level == RG_LEVEL_NORMAL);

    // Tick 1 (t=10000): single 88% CPU spike -> must NOT hard-shed on 1 tick!
    write_file_str(p_stat, "cpu  540 0 0 960 0 0 0\n"); // +440 busy, +60 idle = 88%
    d = resource_guard_tick(&rg, 10000);
    assert(d.sampled && d.level == RG_LEVEL_NORMAL && rg.last_cpu_pct == 88);

    // Tick 2 (t=15000): back to 50% -> streak resets cleanly
    write_file_str(p_stat, "cpu  790 0 0 1210 0 0 0\n"); // +250 busy, +250 idle = 50%
    d = resource_guard_tick(&rg, 15000);
    assert(d.sampled && d.level == RG_LEVEL_NORMAL && rg.hard_cpu_streak == 0);

    // Ticks 3 & 4: two consecutive soft CPU ticks (78%, 79%) -> RG_LEVEL_SHED_SECONDARY
    write_file_str(p_stat, "cpu  1180 0 0 1320 0 0 0\n"); // +390/+110 = 78%
    d = resource_guard_tick(&rg, 20000);
    assert(d.level == RG_LEVEL_NORMAL);
    write_file_str(p_stat, "cpu  1575 0 0 1425 0 0 0\n"); // +395/+105 = 79%
    d = resource_guard_tick(&rg, 25000);
    assert(d.level_changed && d.level == RG_LEVEL_SHED_SECONDARY && strcmp(d.reason, "cpu-soft") == 0);

    // Ticks 5 & 6: two consecutive hard CPU ticks (86%, 88%) -> RG_LEVEL_SHED_ALL!
    write_file_str(p_stat, "cpu  2005 0 0 1495 0 0 0\n"); // +430/+70 = 86%
    d = resource_guard_tick(&rg, 30000);
    assert(d.level == RG_LEVEL_SHED_SECONDARY);
    write_file_str(p_stat, "cpu  2445 0 0 1555 0 0 0\n"); // +440/+60 = 88%
    d = resource_guard_tick(&rg, 35000);
    assert(d.level_changed && d.level == RG_LEVEL_SHED_ALL && strcmp(d.reason, "cpu-hard") == 0);

    // During 20s cooldown (t=40000..50000), even low CPU (20%) keeps SHED_ALL
    write_file_str(p_stat, "cpu  2545 0 0 1955 0 0 0\n"); // 20%
    d = resource_guard_tick(&rg, 45000);
    assert(!d.level_changed && d.level == RG_LEVEL_SHED_ALL);

    // After cooldown expires (t=55000) with healthy CPU/RAM/TXQ -> recovers to NORMAL!
    write_file_str(p_stat, "cpu  2645 0 0 2355 0 0 0\n"); // 20%
    d = resource_guard_tick(&rg, 55000);
    assert(d.level_changed && d.level == RG_LEVEL_NORMAL && strcmp(d.reason, "recovered") == 0);

    // DVR TX queue protection (> 150000 B = 0x249F0 -> use 0x28000 = 163840 B for 2 ticks)
    write_file_str(p_tcp,
        "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt uid timeout inode\n"
        "   0: 0A0200C0:022A 0B0200C0:C123 01 00028000:00000000 00:00000000 00000000 0 0 1\n");
    write_file_str(p_stat, "cpu  2745 0 0 2755 0 0 0\n");
    d = resource_guard_tick(&rg, 60000);
    assert(d.level == RG_LEVEL_NORMAL);
    write_file_str(p_stat, "cpu  2845 0 0 3155 0 0 0\n");
    d = resource_guard_tick(&rg, 65000);
    assert(d.level_changed && d.level == RG_LEVEL_SHED_ALL && strcmp(d.reason, "dvr-txq-hard") == 0);

    // MemFree < 65536 KiB -> immediate SHED_ALL
    write_file_str(p_tcp,
        "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt uid timeout inode\n"
        "   0: 0A0200C0:022A 0B0200C0:C123 01 00000000:00000000 00:00000000 00000000 0 0 1\n");
    write_file_str(p_stat, "cpu  2945 0 0 3555 0 0 0\n");
    d = resource_guard_tick(&rg, 86000);
    assert(d.level == RG_LEVEL_NORMAL);
    write_file_str(p_mem, "MemTotal: 135292 kB\nMemFree: 60000 kB\n");
    write_file_str(p_stat, "cpu  3045 0 0 3955 0 0 0\n");
    d = resource_guard_tick(&rg, 91000);
    assert(d.level_changed && d.level == RG_LEVEL_SHED_ALL && strcmp(d.reason, "memfree-hard") == 0);

    // HAP RSS > 16384 KiB -> immediate SHED_ALL
    write_file_str(p_mem, "MemTotal: 135292 kB\nMemFree: 100000 kB\n");
    write_file_str(p_stat, "cpu  3145 0 0 4355 0 0 0\n");
    d = resource_guard_tick(&rg, 112000);
    assert(d.level == RG_LEVEL_NORMAL);
    write_file_str(p_self, "Name:\tnest-hap-cam\nVmRSS:\t17000 kB\n");
    write_file_str(p_stat, "cpu  3245 0 0 4755 0 0 0\n");
    d = resource_guard_tick(&rg, 117000);
    assert(d.level_changed && d.level == RG_LEVEL_SHED_ALL && strcmp(d.reason, "hap-rss-hard") == 0);

    unlink(p_stat); unlink(p_mem); unlink(p_self); unlink(p_tcp);
    rmdir(netdir); rmdir(selfdir); rmdir(tmpdir);
    printf("[PASS] 4. resource_guard CPU/MemFree/HAP-RSS/DVR-TXQ soft & hard shedding + cooldown recovery\n");
}

int main(void) {
    test_motion_parse_and_nv();
    test_motion_filter_debounce_hold_cooldown();
    test_motion_filter_ir_and_restart_recovery();
    test_resource_guard_dvr_protection();
    printf("ALL MOTION_FILTER & RESOURCE_GUARD UNIT TESTS PASSED\n");
    return 0;
}
