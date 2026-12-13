#include "pulse_counter.hpp"
#include "error_flags.hpp"

#include "hardware/dma.h"
#include "hardware/gpio.h"
#include "hardware/irq.h"
#include "hardware/pio.h"
#include "hardware/sync.h"
#include "hardware/timer.h"
#include "pico/flash.h"
#include "pico/platform.h"
#include "pico/stdlib.h"
#include "pulse_sampler.pio.h"

#include <atomic>

namespace logger {

namespace {

spin_lock_t* g_counter_lock = nullptr;
spin_lock_t* g_queue_lock   = nullptr;

uint16_t g_counters[NUM_CHANNELS]             = {0};
uint8_t  g_integrator[NUM_CHANNELS]           = {0};
bool     g_active_low[NUM_CHANNELS]           = {false};
bool     g_saw_noise[NUM_CHANNELS]            = {false};
uint32_t g_active_low_ms[NUM_CHANNELS]        = {0};
uint32_t g_glitch_rejects[NUM_CHANNELS]       = {0};
uint32_t g_bounce_rejects[NUM_CHANNELS]       = {0};
uint16_t g_max_pulse_ms[NUM_CHANNELS]         = {0};
uint64_t g_last_accepted_tick[NUM_CHANNELS]   = {0};
uint64_t g_sample_tick_ms                     = 0;

alignas(4) uint32_t g_dma_buf_a[DMA_BUF_SAMPLES];
alignas(4) uint32_t g_dma_buf_b[DMA_BUF_SAMPLES];
int g_dma_ch_a = -1;
int g_dma_ch_b = -1;

std::atomic<uint8_t>  g_ready_mask{0}; // bit 0 = buf A ready, bit 1 = buf B ready
std::atomic<uint32_t> g_core1_last_beat_ms{0};
std::atomic<uint32_t> g_interval_seconds{DIFF_SECONDS};
std::atomic<uint32_t> g_interval_gen{0};
std::atomic<uint32_t> g_next_capture_s{DIFF_SECONDS};

IntervalSnapshot g_queue[SNAPSHOT_QUEUE_CAPACITY];
size_t g_q_head  = 0;
size_t g_q_tail  = 0;
size_t g_q_count = 0;

void __not_in_flash_func(dma_irq1_handler)() {
    const uint32_t ints = dma_hw->ints1;
    if (g_dma_ch_a >= 0 && (ints & (1u << g_dma_ch_a))) {
        dma_hw->ints1 = (1u << g_dma_ch_a);
        dma_channel_set_write_addr(g_dma_ch_a, g_dma_buf_a, false);
        g_ready_mask.fetch_or(0x01, std::memory_order_release);
    }
    if (g_dma_ch_b >= 0 && (ints & (1u << g_dma_ch_b))) {
        dma_hw->ints1 = (1u << g_dma_ch_b);
        dma_channel_set_write_addr(g_dma_ch_b, g_dma_buf_b, false);
        g_ready_mask.fetch_or(0x02, std::memory_order_release);
    }
}

void init_pio_and_dma() {
    const PIO pio = pio0;
    const uint sm = 0;
    const uint offset = pio_add_program(pio, &pulse_sampler_program);
    pulse_sampler_program_init(pio, sm, offset, static_cast<float>(PIO_SAMPLE_HZ));

    g_dma_ch_a = dma_claim_unused_channel(true);
    g_dma_ch_b = dma_claim_unused_channel(true);

    dma_channel_config cfg_a = dma_channel_get_default_config(g_dma_ch_a);
    channel_config_set_transfer_data_size(&cfg_a, DMA_SIZE_32);
    channel_config_set_read_increment(&cfg_a, false);
    channel_config_set_write_increment(&cfg_a, true);
    channel_config_set_dreq(&cfg_a, pio_get_dreq(pio, sm, false));
    channel_config_set_chain_to(&cfg_a, static_cast<uint>(g_dma_ch_b));

    dma_channel_config cfg_b = dma_channel_get_default_config(g_dma_ch_b);
    channel_config_set_transfer_data_size(&cfg_b, DMA_SIZE_32);
    channel_config_set_read_increment(&cfg_b, false);
    channel_config_set_write_increment(&cfg_b, true);
    channel_config_set_dreq(&cfg_b, pio_get_dreq(pio, sm, false));
    channel_config_set_chain_to(&cfg_b, static_cast<uint>(g_dma_ch_a));

    dma_channel_configure(g_dma_ch_a, &cfg_a, g_dma_buf_a, &pio->rxf[sm], DMA_BUF_SAMPLES, false);
    dma_channel_configure(g_dma_ch_b, &cfg_b, g_dma_buf_b, &pio->rxf[sm], DMA_BUF_SAMPLES, false);

    dma_channel_set_irq1_enabled(g_dma_ch_a, true);
    dma_channel_set_irq1_enabled(g_dma_ch_b, true);
    irq_set_exclusive_handler(DMA_IRQ_1, dma_irq1_handler);
    irq_set_enabled(DMA_IRQ_1, true);

    dma_channel_start(g_dma_ch_a);
}

} // namespace

void pulse_counter_init() {
    if (!g_counter_lock) {
        g_counter_lock = spin_lock_instance(static_cast<uint>(spin_lock_claim_unused(true)));
    }
    if (!g_queue_lock) {
        g_queue_lock = spin_lock_instance(static_cast<uint>(spin_lock_claim_unused(true)));
    }

    g_sample_tick_ms = 0;
    g_q_head = g_q_tail = g_q_count = 0;
    g_ready_mask.store(0, std::memory_order_release);
    g_next_capture_s.store(
        static_cast<uint32_t>(time_us_64() / 1000000ULL) + g_interval_seconds.load(std::memory_order_acquire),
        std::memory_order_release);

    for (size_t ch = 0; ch < NUM_CHANNELS; ++ch) {
        const uint8_t pin = CHANNEL_GPIOS[ch];
        g_counters[ch]           = 0;
        g_integrator[ch]         = 0;
        g_active_low[ch]         = false;
        g_saw_noise[ch]          = false;
        g_active_low_ms[ch]      = 0;
        g_glitch_rejects[ch]     = 0;
        g_bounce_rejects[ch]     = 0;
        g_max_pulse_ms[ch]       = 0;
        g_last_accepted_tick[ch] = 0;

        gpio_init(pin);
        gpio_set_dir(pin, GPIO_IN);
        gpio_pull_up(pin);
    }

    g_core1_last_beat_ms.store(to_ms_since_boot(get_absolute_time()), std::memory_order_release);
}

void __not_in_flash_func(pulse_counter_process_samples)(const uint32_t* samples, size_t count) {
    const uint32_t saved_irq = spin_lock_blocking(g_counter_lock);

    for (size_t s = 0; s < count; ++s) {
        const uint32_t pins = samples[s];
        ++g_sample_tick_ms;

        for (size_t ch = 0; ch < NUM_CHANNELS; ++ch) {
            const bool is_low = ((pins & (1u << CHANNEL_GPIOS[ch])) == 0);
            if (is_low) {
                if (g_integrator[ch] < GLITCH_FILTER_MS) {
                    ++g_integrator[ch];
                }
                if (!g_active_low[ch]) {
                    g_saw_noise[ch] = true;
                    if (g_integrator[ch] >= GLITCH_FILTER_MS) {
                        g_active_low[ch]    = true;
                        g_saw_noise[ch]     = false;
                        g_active_low_ms[ch] = GLITCH_FILTER_MS;
                        if (g_max_pulse_ms[ch] < GLITCH_FILTER_MS) {
                            g_max_pulse_ms[ch] = GLITCH_FILTER_MS;
                        }
                        if (g_last_accepted_tick[ch] == 0 ||
                            (g_sample_tick_ms - g_last_accepted_tick[ch]) >= DEBOUNCE_MS) {
                            if (g_counters[ch] < UINT16_MAX) {
                                ++g_counters[ch];
                                if (g_counters[ch] == UINT16_MAX) {
                                    error_flags_set(ERR_CHANNEL_SATURATED);
                                }
                            } else {
                                error_flags_set(ERR_CHANNEL_SATURATED);
                            }
                            g_last_accepted_tick[ch] = g_sample_tick_ms;
                        } else {
                            ++g_bounce_rejects[ch];
                        }
                    }
                } else {
                    if (g_active_low_ms[ch] < UINT32_MAX) {
                        ++g_active_low_ms[ch];
                    }
                    const uint16_t clamped_ms = (g_active_low_ms[ch] > UINT16_MAX)
                                                  ? UINT16_MAX
                                                  : static_cast<uint16_t>(g_active_low_ms[ch]);
                    if (clamped_ms > g_max_pulse_ms[ch]) {
                        g_max_pulse_ms[ch] = clamped_ms;
                    }
                    if (g_active_low_ms[ch] >= SWITCH_STUCK_LOW_MS) {
                        error_flags_set(ERR_SWITCH_STUCK_LOW);
                    }
                }
            } else {
                if (g_integrator[ch] > 0) {
                    --g_integrator[ch];
                }
                if (g_integrator[ch] == 0) {
                    if (g_active_low[ch]) {
                        g_active_low[ch]    = false;
                        g_active_low_ms[ch] = 0;
                        g_saw_noise[ch]     = false;
                    } else if (g_saw_noise[ch]) {
                        ++g_glitch_rejects[ch];
                        g_saw_noise[ch] = false;
                    }
                } else if (g_active_low[ch]) {
                    if (g_active_low_ms[ch] < UINT32_MAX) {
                        ++g_active_low_ms[ch];
                    }
                    if (g_active_low_ms[ch] >= SWITCH_STUCK_LOW_MS) {
                        error_flags_set(ERR_SWITCH_STUCK_LOW);
                    }
                }
            }
        }
    }

    spin_unlock(g_counter_lock, saved_irq);
}

void pulse_counter_snapshot_and_reset(std::array<uint16_t, NUM_CHANNELS>& out_counters) {
    const uint32_t saved_irq = spin_lock_blocking(g_counter_lock);
    for (size_t ch = 0; ch < NUM_CHANNELS; ++ch) {
        out_counters[ch] = g_counters[ch];
        g_counters[ch] = 0;
    }
    spin_unlock(g_counter_lock, saved_irq);
}

void pulse_counter_peek(std::array<uint16_t, NUM_CHANNELS>& out_counters) {
    const uint32_t saved_irq = spin_lock_blocking(g_counter_lock);
    for (size_t ch = 0; ch < NUM_CHANNELS; ++ch) {
        out_counters[ch] = g_counters[ch];
    }
    spin_unlock(g_counter_lock, saved_irq);
}

void pulse_counter_enqueue_snapshot(const IntervalSnapshot& snap) {
    const uint32_t saved_irq = spin_lock_blocking(g_queue_lock);
    if (g_q_count < SNAPSHOT_QUEUE_CAPACITY) {
        g_queue[g_q_tail] = snap;
        g_q_tail = (g_q_tail + 1) % SNAPSHOT_QUEUE_CAPACITY;
        ++g_q_count;
    } else {
        error_flags_set(ERR_QUEUE_OVERFLOW);
        const size_t newest = (g_q_tail + SNAPSHOT_QUEUE_CAPACITY - 1) % SNAPSHOT_QUEUE_CAPACITY;
        for (size_t ch = 0; ch < NUM_CHANNELS; ++ch) {
            const uint32_t sum = static_cast<uint32_t>(g_queue[newest].counters[ch]) + snap.counters[ch];
            if (sum >= UINT16_MAX) {
                g_queue[newest].counters[ch] = UINT16_MAX;
                error_flags_set(ERR_CHANNEL_SATURATED);
            } else {
                g_queue[newest].counters[ch] = static_cast<uint16_t>(sum);
            }
        }
    }
    spin_unlock(g_queue_lock, saved_irq);
}

bool pulse_counter_pop_snapshot(IntervalSnapshot& out_snapshot) {
    const uint32_t saved_irq = spin_lock_blocking(g_queue_lock);
    if (g_q_count == 0) {
        spin_unlock(g_queue_lock, saved_irq);
        return false;
    }
    out_snapshot = g_queue[g_q_head];
    g_q_head = (g_q_head + 1) % SNAPSHOT_QUEUE_CAPACITY;
    --g_q_count;
    spin_unlock(g_queue_lock, saved_irq);
    return true;
}

uint32_t pulse_counter_core1_heartbeat_ms() {
    return g_core1_last_beat_ms.load(std::memory_order_acquire);
}

bool pulse_counter_any_stuck_low() {
    return pulse_counter_stuck_low_mask() != 0;
}

uint16_t pulse_counter_stuck_low_mask() {
    if (!g_counter_lock) return 0;
    const uint32_t saved_irq = spin_lock_blocking(g_counter_lock);
    uint16_t mask = 0;
    for (size_t ch = 0; ch < NUM_CHANNELS; ++ch) {
        if (g_active_low[ch] && g_active_low_ms[ch] >= SWITCH_STUCK_LOW_MS) {
            mask |= static_cast<uint16_t>(1u << ch);
        }
    }
    spin_unlock(g_counter_lock, saved_irq);
    return mask;
}

void pulse_counter_get_health(PulseHealthInfo& out) {
    out = PulseHealthInfo{};
    if (!g_counter_lock) return;
    const uint32_t saved_irq = spin_lock_blocking(g_counter_lock);
    for (size_t ch = 0; ch < NUM_CHANNELS; ++ch) {
        out.glitch_rejects[ch] = g_glitch_rejects[ch];
        out.bounce_rejects[ch] = g_bounce_rejects[ch];
        out.ch_max_pulse_ms[ch] = g_max_pulse_ms[ch];
        out.total_glitch_rejects += g_glitch_rejects[ch];
        out.total_bounce_rejects += g_bounce_rejects[ch];
        if (g_max_pulse_ms[ch] > out.max_pulse_ms) {
            out.max_pulse_ms = g_max_pulse_ms[ch];
        }
        if (g_active_low[ch] && g_active_low_ms[ch] >= SWITCH_STUCK_LOW_MS) {
            out.stuck_mask |= static_cast<uint16_t>(1u << ch);
            const uint32_t sec = g_active_low_ms[ch] / 1000u;
            out.ch_stuck_sec[ch] = (sec > UINT16_MAX) ? UINT16_MAX : static_cast<uint16_t>(sec);
        }
    }
    spin_unlock(g_counter_lock, saved_irq);
}

uint16_t pulse_counter_raw_low_mask() {
    uint16_t mask = 0;
    for (size_t ch = 0; ch < NUM_CHANNELS; ++ch) {
        if (!gpio_get(CHANNEL_GPIOS[ch])) {
            mask |= static_cast<uint16_t>(1u << ch);
        }
    }
    return mask;
}

size_t pulse_counter_queue_depth() {
    if (!g_queue_lock) return 0;
    const uint32_t saved_irq = spin_lock_blocking(g_queue_lock);
    const size_t n = g_q_count;
    spin_unlock(g_queue_lock, saved_irq);
    return n;
}

uint32_t pulse_counter_next_snapshot_in_seconds() {
    const uint32_t now_s = static_cast<uint32_t>(time_us_64() / 1000000ULL);
    const uint32_t target_s = g_next_capture_s.load(std::memory_order_acquire);
    return (target_s > now_s) ? (target_s - now_s) : 0u;
}

void pulse_counter_set_interval_seconds(uint32_t interval_sec) {
    if (interval_sec == 0) interval_sec = DIFF_SECONDS;
    g_interval_seconds.store(interval_sec, std::memory_order_release);
    g_interval_gen.fetch_add(1, std::memory_order_acq_rel);
}

uint32_t pulse_counter_get_interval_seconds() {
    return g_interval_seconds.load(std::memory_order_acquire);
}

void __not_in_flash_func(pulse_counter_core1_entry)() {
    flash_safe_execute_core_init();
    init_pio_and_dma();

    uint32_t local_gen = g_interval_gen.load(std::memory_order_acquire);
    uint64_t interval_us = static_cast<uint64_t>(g_interval_seconds.load(std::memory_order_acquire)) * 1000000ULL;
    uint64_t next_capture_us = time_us_64() + interval_us;
    g_next_capture_s.store(static_cast<uint32_t>(next_capture_us / 1000000ULL), std::memory_order_release);

    while (true) {
        g_core1_last_beat_ms.store(to_ms_since_boot(get_absolute_time()), std::memory_order_release);

        const uint32_t cur_gen = g_interval_gen.load(std::memory_order_acquire);
        if (cur_gen != local_gen) {
            local_gen = cur_gen;
            interval_us = static_cast<uint64_t>(g_interval_seconds.load(std::memory_order_acquire)) * 1000000ULL;
            next_capture_us = time_us_64() + interval_us;
            g_next_capture_s.store(static_cast<uint32_t>(next_capture_us / 1000000ULL), std::memory_order_release);
        }

        const uint8_t ready = g_ready_mask.exchange(0, std::memory_order_acq_rel);
        if (ready & 0x01) {
            pulse_counter_process_samples(g_dma_buf_a, DMA_BUF_SAMPLES);
        }
        if (ready & 0x02) {
            pulse_counter_process_samples(g_dma_buf_b, DMA_BUF_SAMPLES);
        }

        const uint64_t now_us = time_us_64();
        if (now_us >= next_capture_us) {
            IntervalSnapshot snap{};
            pulse_counter_snapshot_and_reset(snap.counters);
            snap.capture_uptime_us = now_us;
            pulse_counter_enqueue_snapshot(snap);

            next_capture_us += interval_us;
            if (next_capture_us <= now_us) {
                next_capture_us = now_us + interval_us;
            }
            g_next_capture_s.store(static_cast<uint32_t>(next_capture_us / 1000000ULL), std::memory_order_release);
        }

        sleep_ms(2);
    }
}

} // namespace logger
