#include "nest_abr.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void apply(nest_abr_t *abr, const nest_abr_obs_t *obs, uint32_t now,
                  nest_abr_decision_t *out) {
    nest_abr_decision_t d = nest_abr_step(abr, obs, now);
    if (d.changed) abr->cur_bitrate = d.next_bitrate;
    if (out) *out = d;
}

int main(void) {
    /* 1. Validate X-HomeKit-Bitrate parser (strict bounds & syntax) */
    assert(nest_abr_parse_hk_hint_kbps(NULL) == 0);
    assert(nest_abr_parse_hk_hint_kbps("") == 0);
    assert(nest_abr_parse_hk_hint_kbps("-300") == 0);
    assert(nest_abr_parse_hk_hint_kbps("300kbps") == 0);
    assert(nest_abr_parse_hk_hint_kbps("32") == 0);
    assert(nest_abr_parse_hk_hint_kbps("5000") == 0);
    assert(nest_abr_parse_hk_hint_kbps("132") == 132);
    assert(nest_abr_parse_hk_hint_kbps("  299 \r\n") == 299);
    assert(nest_abr_parse_hk_hint_kbps("800") == 800);

    /* 2. Default (--homekit-abr OFF): preserves original external AIMD identically */
    {
        nest_abr_t abr;
        nest_abr_init(&abr, true, 600000, 3000000, 1500000, false, 0, 0, 0);
        assert(abr.cur_bitrate == 1500000);
        nest_abr_obs_t obs = {0};
        obs.loop_playing = 1;
        obs.loop_tcp_playing = true;
        obs.loop_max_queued = 4000;
        obs.hk_req_kbps = 299;
        uint32_t now = 1000;
        for (int i = 0; i < 30; i++, now += 500) apply(&abr, &obs, now, NULL);
        assert(abr.cur_bitrate == 1650000); /* original +150 kbps after 15s clean */
        printf("[PASS] 1. Default --homekit-abr OFF preserves original AIMD verbatim\n");
    }

    /* 3. Standalone HomeKit: stale 2,850 kbps drops immediately to 900 kbps and NEVER ramps to 3 Mbps */
    {
        nest_abr_t abr;
        nest_abr_init(&abr, true, 600000, 3000000, 1500000, true, 0, 0, 0);
        abr.cur_bitrate = 2850000; /* simulate stale pre-session bitrate */
        nest_abr_obs_t obs = {0};
        obs.loop_playing = 1;
        obs.loop_tcp_playing = true;
        obs.loop_max_queued = 3000;
        obs.hk_req_kbps = 299;
        nest_abr_decision_t d;
        apply(&abr, &obs, 1000, &d);
        assert(d.changed && abr.cur_bitrate == 900000 && strcmp(d.reason, "hk-live") == 0);
        /* Run 60 seconds of clean loopback (<4 KB queue): must stay locked at 900 kbps */
        uint32_t now = 1500;
        for (int i = 0; i < 120; i++, now += 500) {
            apply(&abr, &obs, now, &d);
            assert(!d.changed && abr.cur_bitrate == 900000);
        }
        printf("[PASS] 2. Standalone HomeKit drops stale 2850 -> 900 kbps and blocks loopback 3 Mbps ramp\n");
    }

    /* 4. Preview (132 kbps) -> 400 kbps, Live (299 kbps) -> 900 kbps, Talk -> 700 kbps, no burst oscillation */
    {
        nest_abr_t abr;
        nest_abr_init(&abr, true, 600000, 3000000, 1500000, true, 0, 0, 0);
        nest_abr_obs_t obs = {0};
        obs.loop_playing = 1;
        obs.loop_tcp_playing = true;
        obs.hk_req_kbps = 132; /* Apple Home thumbnail preview */
        nest_abr_decision_t d;
        apply(&abr, &obs, 1000, &d);
        assert(d.changed && abr.cur_bitrate == 400000 && strcmp(d.reason, "hk-preview") == 0);

        /* Upgrade to 1080p full-screen live view (vbr=299) */
        obs.hk_req_kbps = 299;
        apply(&abr, &obs, 1500, &d); /* within 1.5s dwell -> waits */
        assert(!d.changed && abr.cur_bitrate == 400000);
        apply(&abr, &obs, 2500, &d); /* >=1.5s dwell -> transitions cleanly */
        assert(d.changed && abr.cur_bitrate == 900000 && strcmp(d.reason, "hk-live") == 0);

        /* Active Talk starts -> immediate drop to 700 kbps */
        obs.talk_active = true;
        apply(&abr, &obs, 3000, &d);
        assert(d.changed && abr.cur_bitrate == 700000 && strcmp(d.reason, "hk-talk") == 0);

        /* Repeated short Talk bursts (2s off, 2s on, 2s off) -> ZERO oscillation during 5s cooldown */
        int changes_during_bursts = 0;
        uint32_t now = 3500;
        for (int burst = 0; burst < 3; burst++) {
            obs.talk_active = false;
            for (int k = 0; k < 4; k++, now += 500) {
                apply(&abr, &obs, now, &d);
                if (d.changed) changes_during_bursts++;
                assert(abr.cur_bitrate == 700000);
            }
            obs.talk_active = true;
            for (int k = 0; k < 4; k++, now += 500) {
                apply(&abr, &obs, now, &d);
                if (d.changed) changes_during_bursts++;
                assert(abr.cur_bitrate == 700000);
            }
        }
        assert(changes_during_bursts == 0);

        /* Talk ends permanently -> holds for 5s cooldown, then restores 900 kbps cleanly */
        obs.talk_active = false;
        for (int k = 0; k < 9; k++, now += 500) {
            apply(&abr, &obs, now, &d);
            assert(!d.changed && abr.cur_bitrate == 700000);
        }
        now += 500;
        apply(&abr, &obs, now, &d);
        assert(d.changed && abr.cur_bitrate == 900000 && strcmp(d.reason, "hk-live") == 0);
        printf("[PASS] 3. Preview(400) -> Live(900) -> Talk(700) + zero burst oscillation + clean recovery\n");
    }

    /* 5. External client joins mid-HomeKit session -> immediate restore; leaves -> clean re-engage */
    {
        nest_abr_t abr;
        nest_abr_init(&abr, true, 600000, 3000000, 1500000, true, 0, 0, 0);
        nest_abr_obs_t obs = {0};
        obs.loop_playing = 1;
        obs.loop_tcp_playing = true;
        obs.hk_req_kbps = 299;
        obs.talk_active = true;
        nest_abr_decision_t d;
        apply(&abr, &obs, 1000, &d);
        assert(abr.cur_bitrate == 700000 && abr.hk_active);

        /* HiLook DVR / external RTSP client joins -> immediately exit HK mode & restore 1500 kbps */
        obs.ext_playing = 1;
        obs.ext_tcp_playing = true;
        obs.ext_max_queued = 2000;
        apply(&abr, &obs, 1500, &d);
        assert(d.changed && abr.cur_bitrate == 1500000 && !abr.hk_active &&
               strcmp(d.reason, "ext-client-restore") == 0);

        /* External client ramps normally on clean network (ignoring loopback) */
        uint32_t now = 2000;
        for (int i = 0; i < 30; i++, now += 500) apply(&abr, &obs, now, NULL);
        assert(abr.cur_bitrate == 1650000);

        /* External client sees Wi-Fi congestion -> drops normally */
        obs.ext_max_queued = 140000;
        apply(&abr, &obs, now, &d);
        assert(d.changed && abr.cur_bitrate == 1150000 && strcmp(d.reason, "spike-queue") == 0);

        /* External client leaves while HomeKit loopback is still playing + Talk active */
        obs.ext_playing = 0;
        obs.ext_tcp_playing = false;
        obs.ext_max_queued = 0;
        now += 500;
        apply(&abr, &obs, now, &d);
        assert(d.changed && abr.cur_bitrate == 700000 && abr.hk_active &&
               strcmp(d.reason, "hk-talk") == 0);
        printf("[PASS] 4. External client join/leave transitions cleanly with shared encoder\n");
    }

    /* 6. Idle reset clears stale bitrate after all clients disconnect */
    {
        nest_abr_t abr;
        nest_abr_init(&abr, true, 600000, 3000000, 1500000, true, 0, 0, 0);
        abr.cur_bitrate = 2850000;
        nest_abr_obs_t idle = {0};
        nest_abr_decision_t d;
        apply(&abr, &idle, 10000, &d);
        assert(!d.changed && abr.cur_bitrate == 2850000);
        apply(&abr, &idle, 14500, &d);
        assert(!d.changed && abr.cur_bitrate == 2850000);
        apply(&abr, &idle, 15000, &d);
        assert(d.changed && abr.cur_bitrate == 1500000 && strcmp(d.reason, "idle-reset") == 0);
        printf("[PASS] 5. Idle reset clears stale bitrate between sessions\n");
    }

    /* 7. High-Quality Live View Bitrate Evaluation Matrix (900/1200/1500/1800/2000 kbps)
     *    Preview=400 kbps, Active Talk=700 kbps, clean post-Talk Live restoration,
     *    while production defaults remain strictly 400 / 900 / 700 kbps. */
    {
        nest_abr_t def_abr;
        nest_abr_init(&def_abr, true, 600000, 3000000, 1500000, true, 0, 0, 0);
        assert(def_abr.hk_preview_bps == 400000 &&
               def_abr.hk_live_bps == 900000 &&
               def_abr.hk_talk_bps == 700000);

        const uint32_t live_candidates[] = {900, 1200, 1500, 1800, 2000};
        for (size_t i = 0; i < sizeof live_candidates / sizeof live_candidates[0]; ++i) {
            uint32_t live_k = live_candidates[i];
            nest_abr_t abr;
            nest_abr_init(&abr, true, 600000, 3000000, 1500000, true, 400, live_k, 700);
            assert(abr.hk_preview_bps == 400000 &&
                   abr.hk_live_bps == live_k * 1000u &&
                   abr.hk_talk_bps == 700000);
            nest_abr_obs_t obs = {0};
            obs.loop_playing = 1;
            obs.loop_tcp_playing = true;
            obs.hk_req_kbps = 132;
            nest_abr_decision_t d;
            apply(&abr, &obs, 1000, &d);
            assert(abr.cur_bitrate == 400000 && strcmp(d.reason, "hk-preview") == 0);

            /* Switch to Live -> climbs to exact candidate after 1.5s dwell */
            obs.hk_req_kbps = 299;
            apply(&abr, &obs, 2600, &d);
            assert(d.changed && abr.cur_bitrate == live_k * 1000u &&
                   strcmp(d.reason, "hk-live") == 0);

            /* Active Talk -> immediately drops to 700 kbps */
            obs.talk_active = true;
            apply(&abr, &obs, 3100, &d);
            assert(d.changed && abr.cur_bitrate == 700000 &&
                   strcmp(d.reason, "hk-talk") == 0);

            /* Release Talk -> holds 5s cooldown, then restores exact live_k */
            obs.talk_active = false;
            uint32_t now = 3600;
            for (int k = 0; k < 9; ++k, now += 500) {
                apply(&abr, &obs, now, &d);
                assert(!d.changed && abr.cur_bitrate == 700000);
            }
            now += 500;
            apply(&abr, &obs, now, &d);
            assert(d.changed && abr.cur_bitrate == live_k * 1000u &&
                   strcmp(d.reason, "hk-live") == 0);
        }
        printf("[PASS] 6. Live bitrate matrix (900/1200/1500/1800/2000 kbps) + 700k Talk + restore + unchanged 400/900/700 defaults\n");
    }

    /* Duplex does not enter the ABR calculation. Reproduce a low
     * mid-stream hint, even if Home still shows a full-screen view. */
    {
        nest_abr_t abr;
        nest_abr_init(&abr, true, 600000, 3000000, 1500000, true, 600, 2000, 1200);
        nest_abr_obs_t obs = {.loop_playing=1, .loop_tcp_playing=true, .hk_req_kbps=132};
        apply(&abr, &obs, 1000, NULL);
        assert(abr.cur_bitrate == 600000);
        obs.hk_req_kbps = 299;
        apply(&abr, &obs, 3000, NULL);
        assert(abr.cur_bitrate == 2000000);
        obs.hk_req_kbps = 132;
        apply(&abr, &obs, 8000, NULL);
        assert(abr.cur_bitrate == 600000);
        obs.talk_active = true;
        apply(&abr, &obs, 10000, NULL);
        assert(abr.cur_bitrate == 1200000);
        obs.talk_active = false;
        apply(&abr, &obs, 14500, NULL);
        assert(abr.cur_bitrate == 1200000);
        apply(&abr, &obs, 15000, NULL);
        assert(abr.cur_bitrate == 600000);
        obs.hk_req_kbps = 299;
        apply(&abr, &obs, 17000, NULL);
        assert(abr.cur_bitrate == 2000000);
        obs.loop_skipped = true;
        apply(&abr, &obs, 19000, NULL);
        assert(abr.cur_bitrate == 1500000);
        obs.loop_skipped = false;
        apply(&abr, &obs, 22000, NULL);
        assert(abr.cur_bitrate == 1500000);
        printf("[PASS] 7. 600/2000/1200 profile, low reconfigure, Talk hold and queue backoff\n");
    }

    /* 8. Explicit X-HomeKit-Mode session-state tracking (preview / live / constrained / lowres):
     *    - Initial preview (600 kbps) + Talk stays <= 600 kbps (never bumps up)
     *    - HD Live (2000 kbps) -> bitrate-only constrained (1200 kbps, NOT 600 preview)
     *    - Explicit resolution downgrade (lowres -> 600 kbps) -> upward recovery (1200 -> 2000)
     *    - Post-Talk restoration returns to active mode (live=2000, constrained=1200, lowres=600) */
    {
        assert(nest_abr_parse_hk_mode(NULL) == NEST_HK_MODE_NONE);
        assert(nest_abr_parse_hk_mode("") == NEST_HK_MODE_NONE);
        assert(nest_abr_parse_hk_mode("bogus") == NEST_HK_MODE_NONE);
        assert(nest_abr_parse_hk_mode("preview") == NEST_HK_MODE_PREVIEW);
        assert(nest_abr_parse_hk_mode(" lowres \r\n") == NEST_HK_MODE_LOW_RES);
        assert(nest_abr_parse_hk_mode("CONSTRAINED") == NEST_HK_MODE_CONSTRAINED);
        assert(nest_abr_parse_hk_mode("live") == NEST_HK_MODE_LIVE);

        nest_abr_t abr;
        nest_abr_init(&abr, true, 600000, 3000000, 1500000, true, 600, 2000, 1200);
        assert(abr.hk_preview_bps == 600000 && abr.hk_constrained_bps == 1200000 &&
               abr.hk_live_bps == 2000000 && abr.hk_talk_bps == 1200000);

        nest_abr_obs_t obs = {.loop_playing=1, .loop_tcp_playing=true,
                              .hk_req_kbps=132, .hk_mode=NEST_HK_MODE_PREVIEW};
        nest_abr_decision_t d;
        apply(&abr, &obs, 1000, &d);
        assert(d.changed && abr.cur_bitrate == 600000 && strcmp(d.reason, "hk-preview") == 0);

        /* Talk while in Preview must NOT increase bitrate above 600 kbps */
        obs.talk_active = true;
        apply(&abr, &obs, 3000, &d);
        assert(!d.changed && abr.cur_bitrate == 600000);
        obs.talk_active = false;
        apply(&abr, &obs, 9000, &d);
        assert(!d.changed && abr.cur_bitrate == 600000);

        /* Open HD Live View -> 2000 kbps */
        obs.hk_req_kbps = 802;
        obs.hk_mode = NEST_HK_MODE_LIVE;
        apply(&abr, &obs, 11000, &d);
        assert(d.changed && abr.cur_bitrate == 2000000 && strcmp(d.reason, "hk-live") == 0);

        /* Mid-stream bitrate-only reconfigure (vbr=132 while HD) -> constrained 1200 kbps (NOT 600 preview) */
        obs.hk_req_kbps = 132;
        obs.hk_mode = NEST_HK_MODE_CONSTRAINED;
        apply(&abr, &obs, 13000, &d);
        assert(d.changed && abr.cur_bitrate == 1200000 && strcmp(d.reason, "hk-constrained") == 0);

        /* Active Talk while constrained -> stays 1200 kbps; post-Talk stays constrained 1200 kbps */
        obs.talk_active = true;
        apply(&abr, &obs, 14000, &d);
        assert(!d.changed && abr.cur_bitrate == 1200000);
        obs.talk_active = false;
        apply(&abr, &obs, 20000, &d);
        assert(!d.changed && abr.cur_bitrate == 1200000);

        /* Explicit controller resolution downgrade (<=640px) -> honors constraint at 600 kbps (hk-lowres) */
        obs.hk_req_kbps = 132;
        obs.hk_mode = NEST_HK_MODE_LOW_RES;
        apply(&abr, &obs, 22000, &d);
        assert(d.changed && abr.cur_bitrate == 600000 && strcmp(d.reason, "hk-lowres") == 0);

        /* Talk during lowres stays <= 600 kbps */
        obs.talk_active = true;
        apply(&abr, &obs, 23000, &d);
        assert(!d.changed && abr.cur_bitrate == 600000);
        obs.talk_active = false;

        /* Upward reconfigure back to HD Live -> restores 2000 kbps cleanly after cooldown */
        obs.hk_req_kbps = 802;
        obs.hk_mode = NEST_HK_MODE_LIVE;
        apply(&abr, &obs, 29000, &d);
        assert(d.changed && abr.cur_bitrate == 2000000 && strcmp(d.reason, "hk-live") == 0);

        /* Talk during HD Live -> immediate drop to 1200 kbps -> clean post-Talk restore to 2000 kbps */
        obs.talk_active = true;
        apply(&abr, &obs, 30000, &d);
        assert(d.changed && abr.cur_bitrate == 1200000 && strcmp(d.reason, "hk-talk") == 0);
        obs.talk_active = false;
        apply(&abr, &obs, 34500, &d);
        assert(!d.changed && abr.cur_bitrate == 1200000);
        apply(&abr, &obs, 35500, &d);
        assert(d.changed && abr.cur_bitrate == 2000000 && strcmp(d.reason, "hk-live") == 0);

        printf("[PASS] 8. Explicit X-HomeKit-Mode (preview/live/constrained/lowres), upward recovery & post-Talk restore\n");
    }
    printf("ALL 8 NEST_ABR STATE-MACHINE TESTS PASSED\n");
    return 0;
}
