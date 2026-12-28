/* MC892 V2.40 native tick: timer 0 period 27000 at nominal 27 MHz.
 * dly_tsk(1) schedules a timer for TWO ticks; wake/dispatch can be later. */
enum { SH_TURN_TICKS = 32, SH_TURN_UNITS = 96, SH_PROBE_TICKS = 96, SH_REPORT_TICKS = 64 };
typedef struct { unsigned units, last; } ShotPace;
static int shutter_delay(unsigned ms);

static int shot_wait(ShotWatch *w, unsigned phase)
{
    ++w->d.pauses;
    ++w->d.delay_calls_phase[phase];
    ++w->d.delay_req_ticks; /* input argument, not native armed ticks */
    unsigned before = now_ms();
    int rc = shutter_delay(1);
    unsigned elapsed = now_ms() - before;
    w->d.delay_ticks_phase[phase] += elapsed;
    if (elapsed > w->d.delay_max_ticks) w->d.delay_max_ticks = elapsed;
    if (rc) ++w->d.delay_errors;
    else if (!elapsed) ++w->d.delay_zero_calls;
    else if (!w->d.delay_min_ok_ticks || elapsed < w->d.delay_min_ok_ticks)
        w->d.delay_min_ok_ticks = elapsed;
    return rc;
}

static int shot_can_refresh(void)
{
    return sd.port->bytes >= offsetof(S1OpticalV1, shot_display) && sd.port->film_refresh;
}

static void shot_report(ShotWatch *w, unsigned progress, unsigned tick)
{
    if (!shot_can_refresh()) return;
    w->report_time = tick;
    w->d.progress_sent = progress;
    ++w->d.refresh_requests;
    sd.port->film_refresh(progress);
}

/* One elapsed-time check per kernel band. The fallback also works when
 * the firmware clock stops advancing; neither path waits on the sibling.
 * Repaint and descriptor clocks are independent of the RTOS delay rate. */
static int shot_turn_at(ShotPace *p, ShotWatch *w, unsigned phase, unsigned done, unsigned total,
                        unsigned now)
{
    if (++p->units < SH_TURN_UNITS && now - p->last < SH_TURN_TICKS) return 0;
    if (w) {
        unsigned progress = phase << 8 | (done >= total ? 100 : done * 100 / total);
        if (progress > w->d.progress_sent && now - w->report_time >= SH_REPORT_TICKS)
            shot_report(w, progress, now);
        if (now - w->last_probe >= SH_PROBE_TICKS) {
            shot_sample(w);
            w->last_probe = now;
        }
        /* uiTSK keeps an unconsumed dirty edge pending. Publish only
         * progress changes, even when PB1 has been held for many turns. */
        (void)shot_wait(w, phase);
    } else (void)shutter_delay(1);
    p->units = 0;
    p->last = now_ms();
    return 1;
}

static int shot_turn(ShotPace *p, ShotWatch *w, unsigned phase, unsigned done, unsigned total)
{
    return shot_turn_at(p, w, phase, done, total, now_ms());
}
