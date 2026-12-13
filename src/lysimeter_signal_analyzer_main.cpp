/**
 * @file lysimeter_signal_analyzer_main.cpp
 * @brief Standalone Pico 2 W utility firmware sharing the main logger's GPIO config,
 *        PIO pulse sampler, and production pulse_counter module to analyze pouring tests
 *        on Lysimeter 1 (or any channel 0..15), count clicks live, and recommend parameters.
 */
#include "config.hpp"
#include "error_flags.hpp"
#include "pin_finder_meta.hpp"
#include "pulse_counter.hpp"
#include "signal_analyzer.hpp"

#include "hardware/dma.h"
#include "hardware/gpio.h"
#include "hardware/irq.h"
#include "hardware/pio.h"
#include "hardware/sync.h"
#include "hardware/timer.h"
#include "pico/multicore.h"
#include "pico/platform.h"
#include "pico/stdio_usb.h"
#include "pico/stdlib.h"
#include "pulse_sampler.pio.h"

#include <array>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

constexpr size_t ANALYZER_DMA_SAMPLES = 100; // 100 samples @ 10 kHz = 10 ms per ping-pong buffer
constexpr size_t UI_EVENT_CAP         = 32;

enum class CaptureCmd : uint8_t {
    None  = 0,
    Start = 1,
    Stop  = 2,
};

alignas(4) uint32_t g_dma_buf_a[ANALYZER_DMA_SAMPLES];
alignas(4) uint32_t g_dma_buf_b[ANALYZER_DMA_SAMPLES];
int g_dma_ch_a = -1;
int g_dma_ch_b = -1;

std::atomic<uint8_t>    g_ready_mask{0};
std::atomic<uint8_t>    g_target_channel{0};
std::atomic<CaptureCmd> g_cmd{CaptureCmd::None};
std::atomic<bool>       g_capturing{false};

spin_lock_t* g_ui_lock = nullptr;
std::array<logger::AnalyzerClickEvent, UI_EVENT_CAP> g_ui_events{};
size_t g_ui_head  = 0;
size_t g_ui_tail  = 0;
size_t g_ui_count = 0;

std::atomic<uint32_t> g_live_noise_count{0};
std::atomic<uint32_t> g_live_rebound_count{0};
std::atomic<bool>     g_live_stuck_low{false};

logger::SignalAnalyzer       g_analyzer;
logger::AnalyzerSignalReport g_last_report{};
bool                         g_has_report = false;

void __not_in_flash_func(analyzer_dma_irq1_handler)() {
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

void init_analyzer_pio_and_dma() {
    const PIO pio = pio0;
    const uint sm = 0;
    const uint offset = pio_add_program(pio, &pulse_sampler_program);
    const float sample_hz = static_cast<float>(logger::PIO_SAMPLE_HZ * logger::SIGNAL_ANALYZER_OVERSAMPLE);
    pulse_sampler_program_init(pio, sm, offset, sample_hz);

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

    dma_channel_configure(g_dma_ch_a, &cfg_a, g_dma_buf_a, &pio->rxf[sm], ANALYZER_DMA_SAMPLES, false);
    dma_channel_configure(g_dma_ch_b, &cfg_b, g_dma_buf_b, &pio->rxf[sm], ANALYZER_DMA_SAMPLES, false);

    dma_channel_set_irq1_enabled(g_dma_ch_a, true);
    dma_channel_set_irq1_enabled(g_dma_ch_b, true);
    irq_set_exclusive_handler(DMA_IRQ_1, analyzer_dma_irq1_handler);
    irq_set_enabled(DMA_IRQ_1, true);

    dma_channel_start(g_dma_ch_a);
}

void ui_push_event(const logger::AnalyzerClickEvent& ev) {
    const uint32_t saved = spin_lock_blocking(g_ui_lock);
    if (g_ui_count < UI_EVENT_CAP) {
        g_ui_events[g_ui_tail] = ev;
        g_ui_tail = (g_ui_tail + 1u) % UI_EVENT_CAP;
        ++g_ui_count;
    } else {
        g_ui_events[g_ui_tail] = ev;
        g_ui_tail = (g_ui_tail + 1u) % UI_EVENT_CAP;
        g_ui_head = g_ui_tail;
    }
    spin_unlock(g_ui_lock, saved);
}

bool ui_pop_event(logger::AnalyzerClickEvent& out_ev) {
    const uint32_t saved = spin_lock_blocking(g_ui_lock);
    if (g_ui_count == 0) {
        spin_unlock(g_ui_lock, saved);
        return false;
    }
    out_ev = g_ui_events[g_ui_head];
    g_ui_head = (g_ui_head + 1u) % UI_EVENT_CAP;
    --g_ui_count;
    spin_unlock(g_ui_lock, saved);
    return true;
}

void ui_clear_events() {
    const uint32_t saved = spin_lock_blocking(g_ui_lock);
    g_ui_head = g_ui_tail = g_ui_count = 0;
    spin_unlock(g_ui_lock, saved);
}

void process_analyzer_buffer(const uint32_t* samples, size_t count, uint8_t ch) {
    uint32_t decimated[ANALYZER_DMA_SAMPLES];
    size_t dec_count = 0;

    std::array<uint16_t, logger::NUM_CHANNELS> main_counts{};
    logger::pulse_counter_peek(main_counts);

    for (size_t i = 0; i < count; ++i) {
        const bool is_main_tick = g_analyzer.process_sample_word(samples[i], main_counts[ch]);
        if (is_main_tick) {
            decimated[dec_count++] = samples[i];
        }
    }

    if (dec_count > 0) {
        // Feed every OVERSAMPLE-th hardware sample straight into the main firmware's pulse_counter!
        logger::pulse_counter_process_samples(decimated, dec_count);
    }

    logger::pulse_counter_peek(main_counts);
    logger::AnalyzerClickEvent ev{};
    while (g_analyzer.pop_click_event(ev)) {
        ev.main_count = main_counts[ch];
        ui_push_event(ev);
    }

    g_live_noise_count.store(g_analyzer.noise_glitch_events(), std::memory_order_release);
    g_live_rebound_count.store(g_analyzer.rebound_events(), std::memory_order_release);
    g_live_stuck_low.store(
        (logger::pulse_counter_stuck_low_mask() & static_cast<uint16_t>(1u << ch)) != 0,
        std::memory_order_release);
}

void __not_in_flash_func(core1_entry)() {
    init_analyzer_pio_and_dma();

    bool active = false;
    uint8_t active_ch = 0;

    while (true) {
        const CaptureCmd cmd = g_cmd.load(std::memory_order_acquire);
        if (cmd == CaptureCmd::Start && !active) {
            active_ch = g_target_channel.load(std::memory_order_acquire);
            if (active_ch >= logger::NUM_CHANNELS) active_ch = 0;

            logger::error_flags_clear_all();
            logger::pulse_counter_init();
            g_analyzer.reset(active_ch, logger::PIO_SAMPLE_HZ, logger::SIGNAL_ANALYZER_OVERSAMPLE);
            ui_clear_events();
            g_live_noise_count.store(0, std::memory_order_release);
            g_live_rebound_count.store(0, std::memory_order_release);
            g_live_stuck_low.store(false, std::memory_order_release);

            g_ready_mask.exchange(0, std::memory_order_acq_rel);
            active = true;
            g_capturing.store(true, std::memory_order_release);
            g_cmd.store(CaptureCmd::None, std::memory_order_release);
        }

        const uint8_t ready = g_ready_mask.exchange(0, std::memory_order_acq_rel);
        if (active) {
            if (ready & 0x01) {
                process_analyzer_buffer(g_dma_buf_a, ANALYZER_DMA_SAMPLES, active_ch);
            }
            if (ready & 0x02) {
                process_analyzer_buffer(g_dma_buf_b, ANALYZER_DMA_SAMPLES, active_ch);
            }
        }

        if (cmd == CaptureCmd::Stop && active) {
            g_analyzer.finish();
            std::array<uint16_t, logger::NUM_CHANNELS> final_counts{};
            logger::pulse_counter_snapshot_and_reset(final_counts);
            logger::PulseHealthInfo health{};
            logger::pulse_counter_get_health(health);

            logger::AnalyzerClickEvent ev{};
            while (g_analyzer.pop_click_event(ev)) {
                ev.main_count = final_counts[active_ch];
                ui_push_event(ev);
            }

            g_last_report = g_analyzer.build_report(final_counts[active_ch], health);
            active = false;
            g_capturing.store(false, std::memory_order_release);
            g_cmd.store(CaptureCmd::None, std::memory_order_release);
        }

        sleep_ms(1);
    }
}

void print_status(uint8_t ch) {
    const uint8_t gpio = logger::CHANNEL_GPIOS[ch];
    const uint16_t low_mask = logger::pulse_counter_raw_low_mask();
    const bool is_low = (low_mask & static_cast<uint16_t>(1u << ch)) != 0;
    std::printf(
        "  Channel       : Lysimeter %u (Ch %u -> GP%u, Pin %u) | Live Pin=%s\n"
        "  Sampling Rate : %lu Hz (%u us/sample; 10x main PIO_SAMPLE_HZ=%lu Hz)\n"
        "  Main Defaults : GLITCH_FILTER_MS=%u ms | DEBOUNCE_MS=%lu ms | DMA_BUF_SAMPLES=%zu | SWITCH_STUCK_LOW_MS=%u ms\n",
        static_cast<unsigned>(ch + 1),
        static_cast<unsigned>(ch),
        static_cast<unsigned>(gpio),
        static_cast<unsigned>(logger::physical_header_pin(gpio)),
        is_low ? "LOW (closed)" : "HIGH (open/idle)",
        static_cast<unsigned long>(logger::PIO_SAMPLE_HZ * logger::SIGNAL_ANALYZER_OVERSAMPLE),
        static_cast<unsigned>(1000000UL / (logger::PIO_SAMPLE_HZ * logger::SIGNAL_ANALYZER_OVERSAMPLE)),
        static_cast<unsigned long>(logger::PIO_SAMPLE_HZ),
        static_cast<unsigned>(logger::GLITCH_FILTER_MS),
        static_cast<unsigned long>(logger::DEBOUNCE_MS),
        logger::DMA_BUF_SAMPLES,
        static_cast<unsigned>(logger::SWITCH_STUCK_LOW_MS));
    std::fflush(stdout);
}

void print_banner(uint8_t ch) {
    std::printf(
        "\n"
        "========================================================================\n"
        "  Pico 2 W - Lysimeter Signal Analyzer (Shared Main Firmware Engine)\n"
        "========================================================================\n");
    print_status(ch);
    std::printf(
        "\n"
        "  How to calibrate:\n"
        "    1. Wire drain collector reed switch to GP%u (Pin %u) & GND.\n"
        "    2. Press ENTER to start, pour water (include slow drips + fast flow).\n"
        "    3. Press ENTER again to stop and view click counts + recommended params.\n"
        "    4. If count looks off, run 'verify <actual_clicks>' to auto-fit settings.\n"
        "\n"
        "  Type 'help' for full instructions & commands, or press ENTER to start.\n"
        "> ",
        static_cast<unsigned>(logger::CHANNEL_GPIOS[0]),
        static_cast<unsigned>(logger::physical_header_pin(logger::CHANNEL_GPIOS[0])));
    std::fflush(stdout);
}

void print_help() {
    std::printf(
        "\n"
        "==================== Signal Analyzer - How To Use =====================\n"
        "  1) CONNECT : Wire Lysimeter 1 switch between GP%u (Pin %u) and GND.\n"
        "               (Or switch channels before a run with 'ch <0..15>'.)\n"
        "               Run 'status' to verify Pin=HIGH when bucket is at rest.\n"
        "  2) START   : Press ENTER on an empty line to begin 10 kHz capture.\n"
        "  3) POUR    : Pour water into the collector -- try both slow tips and fast\n"
        "               pouring. Live clicks & bounce metrics print as you pour.\n"
        "  4) STOP    : Press ENTER again when done to print the full report:\n"
        "               - Physical Clicks vs Main Firmware Count vs Sim Count\n"
        "               - Recommended GLITCH_FILTER_MS, DEBOUNCE_MS, DMA_BUF_SAMPLES,\n"
        "                 and SWITCH_STUCK_LOW_MS for include/config.hpp\n"
        "  5) VERIFY  : If you counted N real tips and the report didn't match N,\n"
        "               type 'verify <N>' right after the run. It replays your\n"
        "               captured signal to find the exact parameter range for N\n"
        "               (or warns if the switch physically missed closures).\n"
        "\n"
        "Commands:\n"
        "  <ENTER>      Start pouring test (and press ENTER again to stop)\n"
        "  ch <0..15>   Select channel (default 0 = Lysimeter 1 on GP%u, Pin %u)\n"
        "  verify <N>   Solve for GLITCH_FILTER_MS & DEBOUNCE_MS matching N clicks\n"
        "  status       Show active channel, live pin level & compiled defaults\n"
        "  help | ? | h Show this guide\n"
        "========================================================================\n",
        static_cast<unsigned>(logger::CHANNEL_GPIOS[0]),
        static_cast<unsigned>(logger::physical_header_pin(logger::CHANNEL_GPIOS[0])),
        static_cast<unsigned>(logger::CHANNEL_GPIOS[0]),
        static_cast<unsigned>(logger::physical_header_pin(logger::CHANNEL_GPIOS[0])));
}

void print_report(const logger::AnalyzerSignalReport& r) {
    std::printf(
        "\n"
        "==================== Pour Test Calibration Report ====================\n"
        "  Input Channel   : Lysimeter %u (Ch %u -> GP%u, Pin %u)\n"
        "  Test Duration   : %lu.%03lu s @ %lu Hz (0.1 ms resolution)\n"
        "\n"
        "--- Clicks Counted ---------------------------------------------------\n"
        "  Physical Clicks Detected : %lu\n"
        "  Main Firmware Counted    : %u  (glitch_rejects=%lu, bounce_rejects=%lu)\n"
        "  Recommended Sim Count    : %lu%s  (glitch_rejects=%lu, bounce_rejects=%lu)\n",
        static_cast<unsigned>(r.channel + 1),
        static_cast<unsigned>(r.channel),
        static_cast<unsigned>(r.gpio),
        static_cast<unsigned>(logger::physical_header_pin(r.gpio)),
        static_cast<unsigned long>(r.duration_ms / 1000u),
        static_cast<unsigned long>(r.duration_ms % 1000u),
        static_cast<unsigned long>(r.sample_hz),
        static_cast<unsigned long>(r.physical_clicks),
        static_cast<unsigned>(r.main_fw_clicks),
        static_cast<unsigned long>(r.main_fw_glitch_rejects),
        static_cast<unsigned long>(r.main_fw_bounce_rejects),
        static_cast<unsigned long>(r.rec_simulated_clicks),
        r.rec_replay_complete ? "" : " (replay truncated)",
        static_cast<unsigned long>(r.rec_glitch_rejects),
        static_cast<unsigned long>(r.rec_bounce_rejects));

    if (r.physical_clicks > 0) {
        std::printf(
            "\n"
            "--- Measured Signal Characteristics ----------------------------------\n"
            "  Pulse Width (LOW)        : min=%lu.%lu ms | avg=%lu.%lu ms | max=%lu.%lu ms\n"
            "  Min Solid LOW Core       : %lu.%lu ms\n"
            "  Contact Bounce Chatter   : max=%lu.%lu ms | max_edges/click=%u | max_gap=%lu.%lu ms\n"
            "  Post-Tip Rock-Back/Rebnd : %lu event(s) | max_offset=%lu.%lu ms\n"
            "  Isolated EMI Noise (<2ms): %lu spike(s) | max_width=%lu.%lu ms\n",
            static_cast<unsigned long>(r.min_low_ms_x10 / 10u), static_cast<unsigned long>(r.min_low_ms_x10 % 10u),
            static_cast<unsigned long>(r.avg_low_ms_x10 / 10u), static_cast<unsigned long>(r.avg_low_ms_x10 % 10u),
            static_cast<unsigned long>(r.max_low_ms_x10 / 10u), static_cast<unsigned long>(r.max_low_ms_x10 % 10u),
            static_cast<unsigned long>(r.min_contig_low_ms_x10 / 10u), static_cast<unsigned long>(r.min_contig_low_ms_x10 % 10u),
            static_cast<unsigned long>(r.max_bounce_ms_x10 / 10u), static_cast<unsigned long>(r.max_bounce_ms_x10 % 10u),
            static_cast<unsigned>(r.max_edges_per_click),
            static_cast<unsigned long>(r.max_internal_high_ms_x10 / 10u), static_cast<unsigned long>(r.max_internal_high_ms_x10 % 10u),
            static_cast<unsigned long>(r.rebound_events),
            static_cast<unsigned long>(r.max_rebound_offset_ms_x10 / 10u), static_cast<unsigned long>(r.max_rebound_offset_ms_x10 % 10u),
            static_cast<unsigned long>(r.noise_glitch_events),
            static_cast<unsigned long>(r.max_noise_spike_ms_x10 / 10u), static_cast<unsigned long>(r.max_noise_spike_ms_x10 % 10u));

        if (r.min_tip_period_ms_x10 > 0) {
            std::printf(
                "  Fastest Tip Cadence      : min_period=%lu.%lu ms (peak %lu.%lu tips/s)\n",
                static_cast<unsigned long>(r.min_tip_period_ms_x10 / 10u), static_cast<unsigned long>(r.min_tip_period_ms_x10 % 10u),
                static_cast<unsigned long>(r.max_tip_rate_hz_x10 / 10u), static_cast<unsigned long>(r.max_tip_rate_hz_x10 % 10u));
        } else {
            std::printf("  Fastest Tip Cadence      : (need >= 2 clicks to measure interval)\n");
        }
    } else {
        std::printf(
            "\n"
            "--- Signal Diagnostics -----------------------------------------------\n"
            "  No valid clicks detected. Isolated noise spikes: %lu (max %lu.%lu ms).\n"
            "  Verify drain collector is wired to GP%u (Pin %u) & GND.\n",
            static_cast<unsigned long>(r.noise_glitch_events),
            static_cast<unsigned long>(r.max_noise_spike_ms_x10 / 10u),
            static_cast<unsigned long>(r.max_noise_spike_ms_x10 % 10u),
            static_cast<unsigned>(r.gpio),
            static_cast<unsigned>(logger::physical_header_pin(r.gpio)));
    }

    std::printf(
        "\n"
        "--- Parameters Needed for Main Program (include/config.hpp) ----------\n"
        "  GLITCH_FILTER_MS    : current=%u ms    -> recommended=%u ms%s\n"
        "  DEBOUNCE_MS         : current=%lu ms   -> recommended=%lu ms%s\n"
        "  DMA_BUF_SAMPLES     : current=%zu      -> recommended=%zu%s\n"
        "  SWITCH_STUCK_LOW_MS : current=%u ms -> recommended=%lu ms%s\n"
        "  PIO_SAMPLE_HZ       : keep=%lu Hz\n",
        static_cast<unsigned>(logger::GLITCH_FILTER_MS),
        static_cast<unsigned>(r.rec_glitch_filter_ms),
        (r.rec_glitch_filter_ms == logger::GLITCH_FILTER_MS) ? " (OK)" : " (UPDATE)",
        static_cast<unsigned long>(logger::DEBOUNCE_MS),
        static_cast<unsigned long>(r.rec_debounce_ms),
        (r.rec_debounce_ms == logger::DEBOUNCE_MS) ? " (OK)" : " (UPDATE)",
        logger::DMA_BUF_SAMPLES,
        r.rec_dma_buf_samples,
        (r.rec_dma_buf_samples == logger::DMA_BUF_SAMPLES) ? " (OK)" : " (UPDATE)",
        static_cast<unsigned>(logger::SWITCH_STUCK_LOW_MS),
        static_cast<unsigned long>(r.rec_stuck_low_ms),
        (r.rec_stuck_low_ms == static_cast<uint32_t>(logger::SWITCH_STUCK_LOW_MS)) ? " (OK)" : " (UPDATE)",
        static_cast<unsigned long>(logger::PIO_SAMPLE_HZ));

    if (r.warn_main_mismatch || r.warn_glitch_tight || r.warn_rate_vs_rebound || r.warn_slow_drain_stuck || r.main_fw_stuck_low) {
        std::printf("\n  Notes & Warnings:\n");
        if (r.warn_main_mismatch) {
            std::printf("   * Main firmware count (%u) differed from physical clicks (%lu) — apply recommended values.\n",
                        static_cast<unsigned>(r.main_fw_clicks),
                        static_cast<unsigned long>(r.physical_clicks));
        }
        if (r.warn_glitch_tight) {
            std::printf("   * EMI noise spike width is close to shortest pulse width; check cable shielding.\n");
        }
        if (r.warn_rate_vs_rebound) {
            std::printf("   * Rebound tail overlaps peak tip rate; pour slower or tune magnet/reed alignment.\n");
        }
        if (r.warn_slow_drain_stuck || r.main_fw_stuck_low) {
            std::printf("   * Long closure detected (max %u ms); check bucket tilt or raise SWITCH_STUCK_LOW_MS.\n",
                        static_cast<unsigned>(r.main_fw_max_pulse_ms));
        }
    }

    std::printf(
        "\n"
        "  Tip: Type 'verify <actual_clicks>' to compare against your manual count,\n"
        "       or press ENTER to start another pouring test.\n"
        "========================================================================\n");
    std::fflush(stdout);
}

void drain_live_events(uint32_t& last_reported_noise, bool& warned_stuck) {
    logger::AnalyzerClickEvent ev{};
    while (ui_pop_event(ev)) {
        const uint32_t t_s  = ev.timestamp_ms / 1000u;
        const uint32_t t_cs = (ev.timestamp_ms % 1000u) / 10u;
        if (ev.gap_ms_x10 > 0) {
            std::printf(
                "[%4lu.%02lus] Click #%4lu | low=%3lu.%lu ms | bounce=%2lu.%lu ms (%2u edges) | gap=%5lu.%lu ms | main_cnt=%u\n",
                static_cast<unsigned long>(t_s), static_cast<unsigned long>(t_cs),
                static_cast<unsigned long>(ev.click_number),
                static_cast<unsigned long>(ev.low_ms_x10 / 10u), static_cast<unsigned long>(ev.low_ms_x10 % 10u),
                static_cast<unsigned long>(ev.bounce_ms_x10 / 10u), static_cast<unsigned long>(ev.bounce_ms_x10 % 10u),
                static_cast<unsigned>(ev.edge_count),
                static_cast<unsigned long>(ev.gap_ms_x10 / 10u), static_cast<unsigned long>(ev.gap_ms_x10 % 10u),
                static_cast<unsigned>(ev.main_count));
        } else {
            std::printf(
                "[%4lu.%02lus] Click #%4lu | low=%3lu.%lu ms | bounce=%2lu.%lu ms (%2u edges) | gap=     --- ms | main_cnt=%u\n",
                static_cast<unsigned long>(t_s), static_cast<unsigned long>(t_cs),
                static_cast<unsigned long>(ev.click_number),
                static_cast<unsigned long>(ev.low_ms_x10 / 10u), static_cast<unsigned long>(ev.low_ms_x10 % 10u),
                static_cast<unsigned long>(ev.bounce_ms_x10 / 10u), static_cast<unsigned long>(ev.bounce_ms_x10 % 10u),
                static_cast<unsigned>(ev.edge_count),
                static_cast<unsigned>(ev.main_count));
        }
        std::fflush(stdout);
    }

    const uint32_t noise = g_live_noise_count.load(std::memory_order_acquire);
    if (noise > last_reported_noise) {
        if (last_reported_noise == 0 || (noise - last_reported_noise) >= 10u) {
            std::printf("  [NOISE] %lu isolated <2 ms EMI glitch(es) rejected\n",
                        static_cast<unsigned long>(noise));
            std::fflush(stdout);
            last_reported_noise = noise;
        }
    }

    const bool stuck = g_live_stuck_low.load(std::memory_order_acquire);
    if (stuck && !warned_stuck) {
        std::printf("  [WARN] Switch held LOW >= %u ms (possible jammed bucket or shorted line)\n",
                    static_cast<unsigned>(logger::SWITCH_STUCK_LOW_MS));
        std::fflush(stdout);
        warned_stuck = true;
    } else if (!stuck) {
        warned_stuck = false;
    }
}

bool start_pour_test(uint8_t ch) {
    const uint8_t gpio = logger::CHANNEL_GPIOS[ch];
    const bool idle_low = (logger::pulse_counter_raw_low_mask() & static_cast<uint16_t>(1u << ch)) != 0;

    std::printf(
        "\n[TEST] Starting capture on Lysimeter %u (Ch %u -> GP%u, Pin %u)...\n",
        static_cast<unsigned>(ch + 1),
        static_cast<unsigned>(ch),
        static_cast<unsigned>(gpio),
        static_cast<unsigned>(logger::physical_header_pin(gpio)));
    if (idle_low) {
        std::printf("[WARN] Pin GP%u is currently LOW before pouring! Check switch resting state.\n",
                    static_cast<unsigned>(gpio));
    }
    std::printf("[TEST] Pour water now! Press ENTER when finished.\n");
    std::fflush(stdout);

    g_target_channel.store(ch, std::memory_order_release);
    g_cmd.store(CaptureCmd::Start, std::memory_order_release);
    while (!g_capturing.load(std::memory_order_acquire)) {
        sleep_ms(1);
    }
    return true;
}

void stop_pour_test(uint32_t& last_reported_noise, bool& warned_stuck) {
    g_cmd.store(CaptureCmd::Stop, std::memory_order_release);
    while (g_capturing.load(std::memory_order_acquire)) {
        sleep_ms(1);
    }
    drain_live_events(last_reported_noise, warned_stuck);
    g_has_report = true;
    print_report(g_last_report);
    std::printf("> ");
    std::fflush(stdout);
}

void handle_idle_command(const char* line,
                         uint8_t& selected_ch,
                         bool& running_test,
                         uint32_t& last_reported_noise,
                         bool& warned_stuck) {
    // Trim leading/trailing whitespace
    while (*line && std::isspace(static_cast<unsigned char>(*line))) ++line;

    char buf[64]{};
    std::strncpy(buf, line, sizeof(buf) - 1);
    size_t len = std::strlen(buf);
    while (len > 0 && std::isspace(static_cast<unsigned char>(buf[len - 1]))) {
        buf[--len] = '\0';
    }

    if (len == 0) {
        last_reported_noise = 0;
        warned_stuck = false;
        running_test = start_pour_test(selected_ch);
        return;
    }

    if (std::strcmp(buf, "help") == 0 || std::strcmp(buf, "?") == 0 || std::strcmp(buf, "h") == 0) {
        print_help();
    } else if (std::strcmp(buf, "status") == 0) {
        print_status(selected_ch);
    } else if (std::strncmp(buf, "ch ", 3) == 0 || std::strcmp(buf, "ch") == 0) {
        if (len <= 3) {
            std::printf("Current channel: %u (Lysimeter %u, GP%u). Usage: ch <0..15>\n",
                        static_cast<unsigned>(selected_ch),
                        static_cast<unsigned>(selected_ch + 1),
                        static_cast<unsigned>(logger::CHANNEL_GPIOS[selected_ch]));
        } else {
            char* endp = nullptr;
            const long v = std::strtol(buf + 3, &endp, 10);
            if (endp == buf + 3 || *endp != '\0' || v < 0 || v >= static_cast<long>(logger::NUM_CHANNELS)) {
                std::printf("Invalid channel. Enter ch <0..%zu>.\n", logger::NUM_CHANNELS - 1);
            } else {
                selected_ch = static_cast<uint8_t>(v);
                std::printf("Selected Lysimeter %u (Ch %u -> GP%u, Pin %u)\n",
                            static_cast<unsigned>(selected_ch + 1),
                            static_cast<unsigned>(selected_ch),
                            static_cast<unsigned>(logger::CHANNEL_GPIOS[selected_ch]),
                            static_cast<unsigned>(logger::physical_header_pin(logger::CHANNEL_GPIOS[selected_ch])));
            }
        }
    } else if (std::strncmp(buf, "verify ", 7) == 0) {
        if (!g_has_report) {
            std::printf("Run a pouring test first (press ENTER) before using 'verify <N>'.\n");
        } else {
            char* endp = nullptr;
            const long actual = std::strtol(buf + 7, &endp, 10);
            if (endp == buf + 7 || *endp != '\0' || actual < 0) {
                std::printf("Usage: verify <non-negative integer actual click count>\n");
            } else {
                const long diff_phys = static_cast<long>(g_last_report.physical_clicks) - actual;
                const long diff_main = static_cast<long>(g_last_report.main_fw_clicks) - actual;
                const long diff_rec  = static_cast<long>(g_last_report.rec_simulated_clicks) - actual;
                std::printf(
                    "Verification vs Manual Count (%ld):\n"
                    "  Physical Clicks    : %lu (diff %+ld)\n"
                    "  Main Firmware      : %u (diff %+ld)\n"
                    "  Recommended Params : %lu (diff %+ld)\n",
                    actual,
                    static_cast<unsigned long>(g_last_report.physical_clicks), diff_phys,
                    static_cast<unsigned>(g_last_report.main_fw_clicks), diff_main,
                    static_cast<unsigned long>(g_last_report.rec_simulated_clicks), diff_rec);

                if (diff_phys == 0 && diff_rec == 0 && diff_main == 0) {
                    std::printf("  -> All counts match your manual count 100%%!\n");
                } else {
                    const auto solved = g_analyzer.solve_for_actual_clicks(static_cast<uint32_t>(actual));
                    if (!solved.replay_complete) {
                        std::printf("  [NOTE] Recording exceeded 4096 transitions; re-test with a shorter pour for full replay.\n");
                    }
                    if (solved.found_exact) {
                        std::printf(
                            "  -> Ground-Truth Fit Found (matches %ld clicks):\n"
                            "     GLITCH_FILTER_MS = %u ms  (safe range %u..%u ms)\n"
                            "     DEBOUNCE_MS      = %lu ms (safe range %lu..%lu ms)\n",
                            actual,
                            static_cast<unsigned>(solved.rec_glitch_filter_ms),
                            static_cast<unsigned>(solved.glitch_min_ms),
                            static_cast<unsigned>(solved.glitch_max_ms),
                            static_cast<unsigned long>(solved.rec_debounce_ms),
                            static_cast<unsigned long>(solved.debounce_min_ms),
                            static_cast<unsigned long>(solved.debounce_max_ms));
                    } else if (actual > static_cast<long>(solved.max_achievable)) {
                        std::printf(
                            "  -> No software parameter yields %ld clicks (max seen on wire: %lu).\n"
                            "     Cause: missed electrical closure (loose wire, reed magnet gap too wide, or <1 ms sweep).\n",
                            actual,
                            static_cast<unsigned long>(solved.max_achievable));
                    } else if (actual < static_cast<long>(solved.min_achievable)) {
                        std::printf(
                            "  -> No software parameter yields as few as %ld clicks (min seen: %lu).\n"
                            "     Cause: severe >15 ms EMI glitches or >250 ms mechanical chatter/rock-back.\n",
                            actual,
                            static_cast<unsigned long>(solved.min_achievable));
                    } else {
                        std::printf(
                            "  -> Closest achievable count: %lu with GLITCH_FILTER_MS=%u ms, DEBOUNCE_MS=%lu ms.\n",
                            static_cast<unsigned long>(solved.simulated_clicks),
                            static_cast<unsigned>(solved.rec_glitch_filter_ms),
                            static_cast<unsigned long>(solved.rec_debounce_ms));
                    }
                }
            }
        }
    } else {
        std::printf("Unknown command '%s'. Type 'help' or press ENTER to start test.\n", buf);
    }

    std::printf("> ");
    std::fflush(stdout);
}

} // namespace

int main() {
    stdio_init_all();

    g_ui_lock = spin_lock_instance(static_cast<uint>(spin_lock_claim_unused(true)));
    logger::pulse_counter_init();
    multicore_launch_core1(core1_entry);

    uint8_t selected_ch = 0; // Lysimeter 1 = Ch 0 = CHANNEL_GPIOS[0] (GP2)
    bool was_usb_connected = false;
    bool skip_next_lf = false;
    bool running_test = false;
    uint32_t last_reported_noise = 0;
    bool warned_stuck = false;

    char cmd_buf[64]{};
    size_t cmd_len = 0;

    while (true) {
        const bool usb_connected = stdio_usb_connected();
        if (usb_connected && !was_usb_connected) {
            sleep_ms(150);
            if (!running_test) {
                print_banner(selected_ch);
            }
        }
        was_usb_connected = usb_connected;

        if (running_test) {
            drain_live_events(last_reported_noise, warned_stuck);
        }

        const int ch = getchar_timeout_us(20000);
        if (ch == PICO_ERROR_TIMEOUT) {
            continue;
        }

        if (ch == '\r' || ch == '\n') {
            if (ch == '\r') {
                skip_next_lf = true;
            } else if (skip_next_lf) {
                skip_next_lf = false;
                continue;
            }

            if (running_test) {
                running_test = false;
                stop_pour_test(last_reported_noise, warned_stuck);
                cmd_len = 0;
            } else {
                std::printf("\n");
                cmd_buf[cmd_len] = '\0';
                cmd_len = 0;
                handle_idle_command(cmd_buf, selected_ch, running_test, last_reported_noise, warned_stuck);
            }
            continue;
        }

        skip_next_lf = false;

        if (running_test) {
            if (ch == 0x03) { // Ctrl+C also stops test cleanly
                running_test = false;
                stop_pour_test(last_reported_noise, warned_stuck);
                cmd_len = 0;
            }
            continue;
        }

        if (ch == 0x08 || ch == 0x7F) { // Backspace / Delete
            if (cmd_len > 0) {
                --cmd_len;
                std::printf("\b \b");
                std::fflush(stdout);
            }
            continue;
        }

        if (ch == 0x03) { // Ctrl+C clears current command line
            cmd_len = 0;
            std::printf("^C\n> ");
            std::fflush(stdout);
            continue;
        }

        if (ch >= 32 && ch < 127 && cmd_len + 1 < sizeof(cmd_buf)) {
            cmd_buf[cmd_len++] = static_cast<char>(ch);
            std::putchar(ch);
            std::fflush(stdout);
        }
    }
}
