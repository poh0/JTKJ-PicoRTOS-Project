/**
 * @file buzzer.c
 * @brief Non-blocking passive piezo buzzer driver for the TKJHAT (RP2040).
 *
 * Uses RP2040 hardware PWM for zero-CPU square-wave generation, Pico SDK 64-bit
 * hardware timer alarms for drift-free note/gap timing, `critical_section_t`
 * for dual-core SMP + IRQ safety, and `pico/sem.h` so `buzzer_wait_done()`
 * works in both bare-metal and FreeRTOS applications.
 */

#include <stdbool.h>
#include "pico/stdlib.h"
#include "pico/time.h"
#include "pico/sem.h"
#include "pico/critical_section.h"
#include "hardware/pwm.h"
#include "hardware/clocks.h"
#include "tkjhat/pins.h"
#include "tkjhat/buzzer.h"

#define BUZZER_MIN_FREQ_HZ     16U
#define BUZZER_MAX_FREQ_HZ     20000U
#define BUZZER_DEFAULT_GAP_MS  10U

/* -------------------------------------------------------------------------- */
/* Private Driver State                                                       */
/* -------------------------------------------------------------------------- */

static critical_section_t buzzer_cs;
static semaphore_t buzzer_done_sem;
static bool buzzer_cs_ready = false;
static volatile bool buzzer_initialized = false;

static uint buzzer_pin = BUZZER_PIN;
static uint buzzer_slice = 0;
static uint buzzer_channel = 0;

static volatile alarm_id_t buzzer_alarm_id = 0;
static volatile bool buzzer_playing = false;

static buzzer_note_t single_note_buf[1];
static const buzzer_note_t * volatile active_melody = NULL;
static volatile size_t melody_len = 0;
static volatile size_t melody_idx = 0;
static volatile bool in_gap = false;
static volatile uint16_t active_gap_ms = 0;

static volatile uint8_t buzzer_volume = 100U;
static volatile uint16_t buzzer_note_gap_ms = BUZZER_DEFAULT_GAP_MS;
static volatile uint32_t current_freq = 0;

/* -------------------------------------------------------------------------- */
/* Low-Level Hardware PWM & State Helpers (Caller Must Hold buzzer_cs)        */
/* -------------------------------------------------------------------------- */

static void buzzer_hw_set_freq_locked(uint32_t freq_hz) {
    current_freq = freq_hz;

    pwm_set_enabled(buzzer_slice, false);
    pwm_set_counter(buzzer_slice, 0);

    if (freq_hz < BUZZER_MIN_FREQ_HZ || freq_hz > BUZZER_MAX_FREQ_HZ || buzzer_volume == 0U) {
        pwm_set_chan_level(buzzer_slice, buzzer_channel, 0);
        return;
    }

    uint32_t wrap = (1000000UL / freq_hz) - 1U;
    uint16_t level = (uint16_t)((wrap * buzzer_volume) / 200U);
    if (level == 0U) {
        level = 1U;
    }

    pwm_set_wrap(buzzer_slice, (uint16_t)wrap);
    pwm_set_chan_level(buzzer_slice, buzzer_channel, level);
    pwm_set_enabled(buzzer_slice, true);
}

static void buzzer_clear_state_locked(void) {
    active_melody = NULL;
    melody_len = 0;
    melody_idx = 0;
    in_gap = false;
    active_gap_ms = 0;
    buzzer_alarm_id = 0;
    buzzer_playing = false;
    buzzer_hw_set_freq_locked(0);
}

static bool buzzer_start_next_note_locked(size_t start_idx, uint32_t *delay_ms_out) {
    for (size_t idx = start_idx; idx < melody_len; idx++) {
        buzzer_note_t note = active_melody[idx];
        if (note.freq_hz == NOTE_END) {
            return false;
        }
        if (note.duration_ms == 0U) {
            continue;
        }

        melody_idx = idx;
        uint16_t gap_ms = buzzer_note_gap_ms;
        if (note.freq_hz != NOTE_REST && gap_ms > 0U && note.duration_ms > gap_ms) {
            active_gap_ms = gap_ms;
            in_gap = false;
            buzzer_hw_set_freq_locked(note.freq_hz);
            *delay_ms_out = note.duration_ms - gap_ms;
        } else {
            active_gap_ms = 0U;
            in_gap = true;
            buzzer_hw_set_freq_locked(note.freq_hz);
            *delay_ms_out = note.duration_ms;
        }
        return true;
    }

    return false;
}

/* -------------------------------------------------------------------------- */
/* Hardware Timer Alarm Callback (IRQ Context)                                */
/* -------------------------------------------------------------------------- */

static int64_t buzzer_alarm_cb(alarm_id_t id, void *user_data) {
    (void)user_data;

    bool completed = false;
    int64_t next_us = 0;

    critical_section_enter_blocking(&buzzer_cs);

    if (buzzer_alarm_id != id) {
        critical_section_exit(&buzzer_cs);
        return 0;
    }

    if (!in_gap && active_gap_ms > 0U) {
        in_gap = true;
        buzzer_hw_set_freq_locked(NOTE_REST);
        next_us = -((int64_t)active_gap_ms * 1000LL);
        critical_section_exit(&buzzer_cs);
        return next_us;
    }

    uint32_t next_delay_ms = 0;
    if (buzzer_start_next_note_locked(melody_idx + 1U, &next_delay_ms)) {
        next_us = -((int64_t)next_delay_ms * 1000LL);
    } else {
        buzzer_clear_state_locked();
        completed = true;
    }

    critical_section_exit(&buzzer_cs);

    if (completed) {
        sem_release(&buzzer_done_sem);
    }

    return next_us;
}

static bool buzzer_start_sequence_locked(const buzzer_note_t *notes, size_t count, bool *signal_done_out) {
    if (buzzer_alarm_id > 0) {
        cancel_alarm(buzzer_alarm_id);
        buzzer_alarm_id = 0;
    }

    active_melody = notes;
    melody_len = count;
    melody_idx = 0;

    uint32_t first_delay_ms = 0;
    if (!buzzer_start_next_note_locked(0U, &first_delay_ms)) {
        buzzer_clear_state_locked();
        *signal_done_out = true;
        return false;
    }

    buzzer_playing = true;
    sem_reset(&buzzer_done_sem, 0);

    buzzer_alarm_id = add_alarm_in_us((uint64_t)first_delay_ms * 1000ULL, buzzer_alarm_cb, NULL, false);
    if (buzzer_alarm_id <= 0) {
        buzzer_clear_state_locked();
        *signal_done_out = true;
        return false;
    }

    *signal_done_out = false;
    return true;
}

/* -------------------------------------------------------------------------- */
/* Public API Implementation                                                  */
/* -------------------------------------------------------------------------- */

void buzzer_init(void) {
    if (!buzzer_cs_ready) {
        critical_section_init(&buzzer_cs);
        sem_init(&buzzer_done_sem, 1, 1);
        buzzer_cs_ready = true;
    }

    buzzer_stop();

    critical_section_enter_blocking(&buzzer_cs);

    buzzer_pin = BUZZER_PIN;
    gpio_set_function(buzzer_pin, GPIO_FUNC_PWM);
    buzzer_slice = pwm_gpio_to_slice_num(buzzer_pin);
    buzzer_channel = pwm_gpio_to_channel(buzzer_pin);

    pwm_config cfg = pwm_get_default_config();
    float div = (float)clock_get_hz(clk_sys) / 1000000.0f;
    pwm_config_set_clkdiv(&cfg, div);
    pwm_init(buzzer_slice, &cfg, false);
    pwm_set_counter(buzzer_slice, 0);
    pwm_set_chan_level(buzzer_slice, buzzer_channel, 0);

    current_freq = 0;
    buzzer_initialized = true;

    critical_section_exit(&buzzer_cs);
}

void buzzer_deinit(void) {
    if (!buzzer_initialized) {
        return;
    }

    buzzer_stop();

    critical_section_enter_blocking(&buzzer_cs);
    pwm_set_enabled(buzzer_slice, false);
    pwm_set_chan_level(buzzer_slice, buzzer_channel, 0);
    gpio_deinit(buzzer_pin);
    buzzer_initialized = false;
    critical_section_exit(&buzzer_cs);
}

void buzzer_set_volume(uint8_t percent) {
    if (percent > 100U) {
        percent = 100U;
    }

    if (!buzzer_cs_ready) {
        buzzer_volume = percent;
        return;
    }

    critical_section_enter_blocking(&buzzer_cs);
    buzzer_volume = percent;
    if (buzzer_initialized && buzzer_playing &&
        current_freq >= BUZZER_MIN_FREQ_HZ && current_freq <= BUZZER_MAX_FREQ_HZ) {
        buzzer_hw_set_freq_locked(current_freq);
    }
    critical_section_exit(&buzzer_cs);
}

void buzzer_set_note_gap(uint16_t gap_ms) {
    if (!buzzer_cs_ready) {
        buzzer_note_gap_ms = gap_ms;
        return;
    }

    critical_section_enter_blocking(&buzzer_cs);
    buzzer_note_gap_ms = gap_ms;
    critical_section_exit(&buzzer_cs);
}

bool buzzer_tone(uint16_t freq_hz, uint16_t duration_ms) {
    if (!buzzer_initialized || duration_ms == 0U || freq_hz == NOTE_END) {
        return false;
    }

    bool signal_done = false;
    critical_section_enter_blocking(&buzzer_cs);

    if (buzzer_alarm_id > 0) {
        cancel_alarm(buzzer_alarm_id);
        buzzer_alarm_id = 0;
    }

    single_note_buf[0].freq_hz = freq_hz;
    single_note_buf[0].duration_ms = duration_ms;

    bool started = buzzer_start_sequence_locked(single_note_buf, 1U, &signal_done);
    critical_section_exit(&buzzer_cs);

    if (signal_done) {
        sem_release(&buzzer_done_sem);
    }

    return started;
}

bool buzzer_play_melody(const buzzer_note_t *notes, size_t count) {
    if (!buzzer_initialized || notes == NULL || count == 0U) {
        return false;
    }

    bool signal_done = false;
    critical_section_enter_blocking(&buzzer_cs);
    bool started = buzzer_start_sequence_locked(notes, count, &signal_done);
    critical_section_exit(&buzzer_cs);

    if (signal_done) {
        sem_release(&buzzer_done_sem);
    }

    return started;
}

void buzzer_stop(void) {
    if (!buzzer_cs_ready) {
        return;
    }

    critical_section_enter_blocking(&buzzer_cs);
    if (buzzer_alarm_id > 0) {
        cancel_alarm(buzzer_alarm_id);
    }
    buzzer_clear_state_locked();
    critical_section_exit(&buzzer_cs);

    sem_release(&buzzer_done_sem);
}

bool buzzer_is_playing(void) {
    if (!buzzer_cs_ready) {
        return false;
    }

    critical_section_enter_blocking(&buzzer_cs);
    bool playing = buzzer_playing;
    critical_section_exit(&buzzer_cs);

    return playing;
}

void buzzer_wait_done(void) {
    if (!buzzer_initialized) {
        return;
    }

    while (buzzer_is_playing()) {
        sem_acquire_blocking(&buzzer_done_sem);
    }
}
