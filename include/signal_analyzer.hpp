/**
 * @file signal_analyzer.hpp
 * @brief High-resolution (10x PIO_SAMPLE_HZ) tipping-bucket signal analyzer, click clusterer,
 *        main-firmware parameter recommender, and leaky-integrator replay verifier.
 */
#pragma once

#include "config.hpp"
#include "pulse_counter.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace logger {

inline constexpr uint32_t SIGNAL_ANALYZER_OVERSAMPLE = 10u; // 10x main PIO_SAMPLE_HZ (10 kHz / 100 us)

struct AnalyzerClickEvent {
    uint32_t click_number = 0;
    uint32_t timestamp_ms = 0;
    uint32_t low_ms_x10   = 0; // Total closure span (tenths of ms, e.g. 423 = 42.3 ms)
    uint32_t bounce_ms_x10 = 0; // Edge chatter duration (tenths of ms)
    uint32_t gap_ms_x10   = 0; // Inter-click period from previous click start (0 for #1)
    uint16_t edge_count   = 0; // LOW/HIGH transitions inside closure (2 = clean)
    uint16_t main_count   = 0; // Live count reported by shared main pulse_counter so far
};

struct AnalyzerSignalReport {
    uint32_t duration_ms               = 0;
    uint32_t sample_hz                 = PIO_SAMPLE_HZ * SIGNAL_ANALYZER_OVERSAMPLE;
    uint8_t  channel                   = 0;
    uint8_t  gpio                      = CHANNEL_GPIOS[0];

    // Physical click & signal metrics
    uint32_t physical_clicks           = 0;
    uint32_t rebound_events            = 0;
    uint32_t noise_glitch_events       = 0;

    uint32_t min_low_ms_x10            = 0;
    uint32_t avg_low_ms_x10            = 0;
    uint32_t max_low_ms_x10            = 0;
    uint32_t min_contig_low_ms_x10     = 0;

    uint32_t max_bounce_ms_x10         = 0;
    uint32_t max_internal_high_ms_x10  = 0;
    uint16_t max_edges_per_click       = 0;

    uint32_t max_noise_spike_ms_x10    = 0;
    uint32_t max_rebound_offset_ms_x10 = 0;

    uint32_t min_tip_period_ms_x10     = 0;
    uint32_t max_tip_rate_hz_x10       = 0; // e.g. 50 = 5.0 tips/s

    // Live shared main-program counts (from logger::pulse_counter)
    uint16_t main_fw_clicks            = 0;
    uint32_t main_fw_glitch_rejects    = 0;
    uint32_t main_fw_bounce_rejects    = 0;
    uint16_t main_fw_max_pulse_ms      = 0;
    bool     main_fw_stuck_low         = false;

    // Recommended config.hpp parameters
    uint8_t  rec_glitch_filter_ms      = GLITCH_FILTER_MS;
    uint32_t rec_debounce_ms           = DEBOUNCE_MS;
    size_t   rec_dma_buf_samples       = DMA_BUF_SAMPLES;
    uint32_t rec_stuck_low_ms          = SWITCH_STUCK_LOW_MS;

    // Replay verification using recommended parameters
    uint32_t rec_simulated_clicks      = 0;
    uint32_t rec_glitch_rejects        = 0;
    uint32_t rec_bounce_rejects        = 0;
    bool     rec_replay_complete       = true;

    // Diagnostic advisories
    bool     warn_no_clicks            = false;
    bool     warn_glitch_tight         = false;
    bool     warn_rate_vs_rebound      = false;
    bool     warn_slow_drain_stuck     = false;
    bool     warn_main_mismatch        = false;
};

struct RunSegment1ms {
    bool     is_low = false;
    uint32_t ms     = 0;
};

struct MainFilterSimResult {
    uint32_t accepted_clicks = 0;
    uint32_t glitch_rejects  = 0;
    uint32_t bounce_rejects  = 0;
    uint16_t max_pulse_ms    = 0;
    bool     stuck_low       = false;
};

struct RecalibrationResult {
    bool     replay_complete     = true;
    bool     found_exact         = false;
    uint32_t target_clicks       = 0;
    uint8_t  rec_glitch_filter_ms = GLITCH_FILTER_MS;
    uint32_t rec_debounce_ms     = DEBOUNCE_MS;
    uint8_t  glitch_min_ms       = 0;
    uint8_t  glitch_max_ms       = 0;
    uint32_t debounce_min_ms     = 0;
    uint32_t debounce_max_ms     = 0;
    uint32_t simulated_clicks    = 0;
    uint32_t min_achievable      = 0;
    uint32_t max_achievable      = 0;
};

MainFilterSimResult simulate_main_filter_runs(const std::vector<RunSegment1ms>& runs,
                                              uint8_t glitch_filter_ms,
                                              uint32_t debounce_ms,
                                              uint32_t stuck_low_ms);

class SignalAnalyzer {
public:
    static constexpr size_t EVENT_QUEUE_CAPACITY = 32;
    static constexpr size_t MAX_RUN_SEGMENTS     = 4096;

    SignalAnalyzer() { reset(0); }

    void reset(uint8_t channel,
               uint32_t main_sample_hz = PIO_SAMPLE_HZ,
               uint32_t oversample = SIGNAL_ANALYZER_OVERSAMPLE);

    // Process one raw 32-GPIO sample word at oversampled cadence (default 10 kHz).
    // Returns true on every `oversample`-th sample (exact main-firmware 1x tick) if caller
    // wants to feed the same word directly into logger::pulse_counter_process_samples().
    bool process_sample_word(uint32_t gpio_word, uint16_t current_main_count = 0);

    // Flush any trailing open pulse at end of pour run and compute recommendations.
    void finish();

    // Update live click-event main count annotation if needed.
    bool pop_click_event(AnalyzerClickEvent& out_event);

    AnalyzerSignalReport build_report(uint16_t main_fw_count, const PulseHealthInfo& main_health) const;

    // Sweep GLITCH_FILTER_MS & DEBOUNCE_MS over recorded 1 ms stream to match user's actual click count.
    RecalibrationResult solve_for_actual_clicks(uint32_t actual_clicks) const;

    uint8_t  channel() const { return channel_; }
    uint8_t  gpio() const { return CHANNEL_GPIOS[channel_]; }
    uint32_t sample_hz() const { return sample_hz_; }
    uint32_t physical_clicks() const { return physical_clicks_; }
    uint32_t noise_glitch_events() const { return noise_glitch_events_; }
    uint32_t rebound_events() const { return rebound_events_; }
    uint32_t duration_ms() const;
    bool     finished() const { return finished_; }

private:
    void finalize_burst(uint16_t current_main_count);
    void push_click_event(const AnalyzerClickEvent& ev);
    void compute_recommendations();

    uint8_t  channel_        = 0;
    uint32_t main_sample_hz_ = PIO_SAMPLE_HZ;
    uint32_t oversample_     = SIGNAL_ANALYZER_OVERSAMPLE;
    uint32_t sample_hz_      = PIO_SAMPLE_HZ * SIGNAL_ANALYZER_OVERSAMPLE;

    uint64_t bounce_merge_ticks_ = 120;
    uint64_t emi_max_ticks_      = 20;
    uint64_t rebound_max_ticks_  = 120;
    uint64_t rebound_win_ticks_  = 650;
    uint64_t long_tip_ticks_     = 150;

    uint64_t total_ticks_     = 0;
    uint32_t decim_phase_     = 0;
    bool     prev_is_low_     = false;
    bool     finished_        = false;

    // Active closure burst tracking
    bool     in_burst_                    = false;
    uint64_t burst_start_tick_            = 0;
    uint64_t burst_last_low_tick_         = 0;
    uint64_t burst_low_ticks_             = 0;
    uint64_t burst_cur_low_ticks_         = 0;
    uint64_t burst_max_contig_low_ticks_  = 0;
    uint64_t burst_cur_high_ticks_        = 0;
    uint64_t burst_max_internal_high_ticks_ = 0;
    uint16_t burst_edges_                 = 0;

    // Click history & aggregate stats
    bool     has_last_click_              = false;
    uint64_t last_click_start_tick_       = 0;
    uint64_t last_click_end_tick_         = 0;
    uint64_t last_click_span_ticks_       = 0;

    uint32_t physical_clicks_             = 0;
    uint32_t rebound_events_              = 0;
    uint32_t noise_glitch_events_         = 0;

    uint64_t min_low_ticks_               = UINT64_MAX;
    uint64_t sum_low_ticks_               = 0;
    uint64_t max_low_ticks_               = 0;
    uint64_t min_contig_low_ticks_        = UINT64_MAX;
    uint64_t max_bounce_ticks_            = 0;
    uint64_t max_internal_high_ticks_     = 0;
    uint16_t max_edges_per_click_         = 0;
    uint64_t max_noise_spike_ticks_       = 0;
    uint64_t max_rebound_offset_ticks_    = 0;
    uint64_t min_tip_period_ticks_        = UINT64_MAX;

    // Decimated 1 ms level runs for exact replay verification
    std::vector<RunSegment1ms> runs_1ms_;
    bool replay_complete_ = true;

    // Ring queue of live click events
    std::array<AnalyzerClickEvent, EVENT_QUEUE_CAPACITY> event_queue_{};
    size_t ev_head_  = 0;
    size_t ev_tail_  = 0;
    size_t ev_count_ = 0;

    // Computed recommendations
    uint8_t  rec_glitch_filter_ms_    = GLITCH_FILTER_MS;
    uint32_t rec_debounce_ms_         = DEBOUNCE_MS;
    size_t   rec_dma_buf_samples_     = DMA_BUF_SAMPLES;
    uint32_t rec_stuck_low_ms_        = SWITCH_STUCK_LOW_MS;
    MainFilterSimResult rec_sim_{};
    bool     warn_no_clicks_          = false;
    bool     warn_glitch_tight_       = false;
    bool     warn_rate_vs_rebound_    = false;
    bool     warn_slow_drain_stuck_   = false;
};

} // namespace logger
