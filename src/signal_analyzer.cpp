#include "signal_analyzer.hpp"

#include <algorithm>

namespace logger {

namespace {

uint64_t ms_to_ticks(uint32_t ms, uint32_t sample_hz) {
    return (static_cast<uint64_t>(ms) * sample_hz + 500ULL) / 1000ULL;
}

uint32_t ticks_to_ms_x10(uint64_t ticks, uint32_t sample_hz) {
    if (sample_hz == 0) return 0;
    return static_cast<uint32_t>((ticks * 10000ULL + (sample_hz / 2u)) / sample_hz);
}

uint32_t ceil_ms_from_ticks(uint64_t ticks, uint32_t sample_hz) {
    if (ticks == 0 || sample_hz == 0) return 0;
    return static_cast<uint32_t>((ticks * 1000ULL + sample_hz - 1ULL) / sample_hz);
}

uint32_t floor_ms_from_ticks(uint64_t ticks, uint32_t sample_hz) {
    if (sample_hz == 0) return 0;
    return static_cast<uint32_t>((ticks * 1000ULL) / sample_hz);
}

uint32_t round_up_5(uint32_t v) {
    return ((v + 4u) / 5u) * 5u;
}

} // namespace

MainFilterSimResult simulate_main_filter_runs(const std::vector<RunSegment1ms>& runs,
                                              uint8_t glitch_filter_ms,
                                              uint32_t debounce_ms,
                                              uint32_t stuck_low_ms) {
    MainFilterSimResult res{};
    if (glitch_filter_ms == 0) glitch_filter_ms = 1;

    uint8_t  integrator         = 0;
    bool     active_low         = false;
    bool     saw_noise          = false;
    uint32_t active_low_ms      = 0;
    uint64_t last_accepted_tick = 0;
    uint64_t tick_ms            = 0;

    for (const RunSegment1ms& seg : runs) {
        for (uint32_t i = 0; i < seg.ms; ++i) {
            ++tick_ms;
            if (seg.is_low) {
                if (integrator < glitch_filter_ms) {
                    ++integrator;
                }
                if (!active_low) {
                    saw_noise = true;
                    if (integrator >= glitch_filter_ms) {
                        active_low    = true;
                        saw_noise     = false;
                        active_low_ms = glitch_filter_ms;
                        if (res.max_pulse_ms < glitch_filter_ms) {
                            res.max_pulse_ms = glitch_filter_ms;
                        }
                        if (last_accepted_tick == 0 || (tick_ms - last_accepted_tick) >= debounce_ms) {
                            ++res.accepted_clicks;
                            last_accepted_tick = tick_ms;
                        } else {
                            ++res.bounce_rejects;
                        }
                    }
                } else {
                    if (active_low_ms < UINT32_MAX) {
                        ++active_low_ms;
                    }
                    const uint16_t clamped = (active_low_ms > UINT16_MAX)
                                             ? UINT16_MAX
                                             : static_cast<uint16_t>(active_low_ms);
                    if (clamped > res.max_pulse_ms) {
                        res.max_pulse_ms = clamped;
                    }
                    if (active_low_ms >= stuck_low_ms) {
                        res.stuck_low = true;
                    }
                }
            } else {
                if (integrator > 0) {
                    --integrator;
                }
                if (integrator == 0) {
                    if (active_low) {
                        active_low    = false;
                        active_low_ms = 0;
                        saw_noise     = false;
                    } else if (saw_noise) {
                        ++res.glitch_rejects;
                        saw_noise = false;
                    }
                } else if (active_low) {
                    if (active_low_ms < UINT32_MAX) {
                        ++active_low_ms;
                    }
                    if (active_low_ms >= stuck_low_ms) {
                        res.stuck_low = true;
                    }
                }
            }
        }
    }
    return res;
}

void SignalAnalyzer::reset(uint8_t channel, uint32_t main_sample_hz, uint32_t oversample) {
    channel_        = (channel < NUM_CHANNELS) ? channel : 0;
    main_sample_hz_ = (main_sample_hz == 0) ? PIO_SAMPLE_HZ : main_sample_hz;
    oversample_     = (oversample == 0) ? SIGNAL_ANALYZER_OVERSAMPLE : oversample;
    sample_hz_      = main_sample_hz_ * oversample_;

    bounce_merge_ticks_ = std::max<uint64_t>(1ULL, ms_to_ticks(12, sample_hz_));
    emi_max_ticks_      = std::max<uint64_t>(1ULL, ms_to_ticks(2, sample_hz_));
    rebound_max_ticks_  = std::max<uint64_t>(1ULL, ms_to_ticks(12, sample_hz_));
    rebound_win_ticks_  = std::max<uint64_t>(1ULL, ms_to_ticks(60, sample_hz_));
    long_tip_ticks_     = std::max<uint64_t>(1ULL, ms_to_ticks(15, sample_hz_));

    total_ticks_ = 0;
    decim_phase_ = 0;
    prev_is_low_ = false;
    finished_    = false;

    in_burst_                      = false;
    burst_start_tick_              = 0;
    burst_last_low_tick_           = 0;
    burst_low_ticks_               = 0;
    burst_cur_low_ticks_           = 0;
    burst_max_contig_low_ticks_    = 0;
    burst_cur_high_ticks_          = 0;
    burst_max_internal_high_ticks_ = 0;
    burst_edges_                   = 0;

    has_last_click_           = false;
    last_click_start_tick_    = 0;
    last_click_end_tick_      = 0;
    last_click_span_ticks_    = 0;

    physical_clicks_          = 0;
    rebound_events_           = 0;
    noise_glitch_events_      = 0;

    min_low_ticks_            = UINT64_MAX;
    sum_low_ticks_            = 0;
    max_low_ticks_            = 0;
    min_contig_low_ticks_     = UINT64_MAX;
    max_bounce_ticks_         = 0;
    max_internal_high_ticks_  = 0;
    max_edges_per_click_      = 0;
    max_noise_spike_ticks_    = 0;
    max_rebound_offset_ticks_ = 0;
    min_tip_period_ticks_     = UINT64_MAX;

    runs_1ms_.clear();
    runs_1ms_.reserve(256);
    replay_complete_ = true;

    ev_head_ = ev_tail_ = ev_count_ = 0;

    rec_glitch_filter_ms_  = GLITCH_FILTER_MS;
    rec_debounce_ms_       = DEBOUNCE_MS;
    rec_dma_buf_samples_   = DMA_BUF_SAMPLES;
    rec_stuck_low_ms_      = SWITCH_STUCK_LOW_MS;
    rec_sim_               = MainFilterSimResult{};
    warn_no_clicks_        = false;
    warn_glitch_tight_     = false;
    warn_rate_vs_rebound_  = false;
    warn_slow_drain_stuck_ = false;
}

bool SignalAnalyzer::process_sample_word(uint32_t gpio_word, uint16_t current_main_count) {
    if (finished_) return false;

    const bool is_low = ((gpio_word & (1u << CHANNEL_GPIOS[channel_])) == 0);
    ++total_ticks_;

    const bool is_main_tick = (decim_phase_ == 0);
    decim_phase_ = (decim_phase_ + 1u) % oversample_;
    if (is_main_tick) {
        if (!runs_1ms_.empty() && runs_1ms_.back().is_low == is_low) {
            ++runs_1ms_.back().ms;
        } else if (runs_1ms_.size() < MAX_RUN_SEGMENTS) {
            runs_1ms_.push_back(RunSegment1ms{is_low, 1u});
        } else {
            replay_complete_ = false;
        }
    }

    if (!in_burst_) {
        if (is_low) {
            in_burst_                      = true;
            burst_start_tick_              = total_ticks_;
            burst_last_low_tick_           = total_ticks_;
            burst_low_ticks_               = 1;
            burst_cur_low_ticks_           = 1;
            burst_max_contig_low_ticks_    = 1;
            burst_cur_high_ticks_          = 0;
            burst_max_internal_high_ticks_ = 0;
            burst_edges_                   = 1;
        }
    } else {
        if (is_low) {
            if (!prev_is_low_) {
                ++burst_edges_;
                if (burst_cur_high_ticks_ > burst_max_internal_high_ticks_) {
                    burst_max_internal_high_ticks_ = burst_cur_high_ticks_;
                }
                burst_cur_high_ticks_ = 0;
                burst_cur_low_ticks_  = 0;
            }
            ++burst_low_ticks_;
            ++burst_cur_low_ticks_;
            if (burst_cur_low_ticks_ > burst_max_contig_low_ticks_) {
                burst_max_contig_low_ticks_ = burst_cur_low_ticks_;
            }
            burst_last_low_tick_ = total_ticks_;
        } else {
            if (prev_is_low_) {
                ++burst_edges_;
                burst_cur_low_ticks_  = 0;
                burst_cur_high_ticks_ = 1;
            } else {
                ++burst_cur_high_ticks_;
            }

            if (burst_cur_high_ticks_ >= bounce_merge_ticks_) {
                finalize_burst(current_main_count);
                in_burst_ = false;
            }
        }
    }

    prev_is_low_ = is_low;
    return is_main_tick;
}

void SignalAnalyzer::finalize_burst(uint16_t current_main_count) {
    if (burst_low_ticks_ == 0 || burst_last_low_tick_ < burst_start_tick_) return;

    const uint64_t span_ticks   = (burst_last_low_tick_ - burst_start_tick_) + 1ULL;
    const uint64_t bounce_ticks = (span_ticks > burst_max_contig_low_ticks_)
                                  ? (span_ticks - burst_max_contig_low_ticks_)
                                  : 0ULL;

    const bool near_prior_long_tip =
        has_last_click_ &&
        (burst_start_tick_ >= last_click_end_tick_) &&
        ((burst_start_tick_ - last_click_end_tick_) < rebound_win_ticks_) &&
        (last_click_span_ticks_ >= long_tip_ticks_);

    // 1) Very brief isolated spikes (< 2.0 ms LOW)
    if (burst_low_ticks_ < emi_max_ticks_) {
        if (near_prior_long_tip) {
            ++rebound_events_;
            const uint64_t offset_ticks = (burst_last_low_tick_ - last_click_start_tick_) + 1ULL;
            if (offset_ticks > max_rebound_offset_ticks_) {
                max_rebound_offset_ticks_ = offset_ticks;
            }
        } else {
            ++noise_glitch_events_;
            if (span_ticks > max_noise_spike_ticks_) {
                max_noise_spike_ticks_ = span_ticks;
            }
        }
        return;
    }

    // 2) Short secondary rock-back pulse shortly after a full-size tip closure
    if (near_prior_long_tip &&
        burst_low_ticks_ < rebound_max_ticks_ &&
        (burst_low_ticks_ * 2ULL) < last_click_span_ticks_) {
        ++rebound_events_;
        const uint64_t offset_ticks = (burst_last_low_tick_ - last_click_start_tick_) + 1ULL;
        if (offset_ticks > max_rebound_offset_ticks_) {
            max_rebound_offset_ticks_ = offset_ticks;
        }
        return;
    }

    // 3) Valid physical tipping-bucket click
    ++physical_clicks_;
    sum_low_ticks_ += span_ticks;
    if (span_ticks < min_low_ticks_) min_low_ticks_ = span_ticks;
    if (span_ticks > max_low_ticks_) max_low_ticks_ = span_ticks;
    if (burst_max_contig_low_ticks_ < min_contig_low_ticks_) {
        min_contig_low_ticks_ = burst_max_contig_low_ticks_;
    }
    if (bounce_ticks > max_bounce_ticks_) max_bounce_ticks_ = bounce_ticks;
    if (burst_max_internal_high_ticks_ > max_internal_high_ticks_) {
        max_internal_high_ticks_ = burst_max_internal_high_ticks_;
    }
    if (burst_edges_ > max_edges_per_click_) max_edges_per_click_ = burst_edges_;

    uint64_t period_ticks = 0;
    if (has_last_click_ && burst_start_tick_ > last_click_start_tick_) {
        period_ticks = burst_start_tick_ - last_click_start_tick_;
        if (period_ticks < min_tip_period_ticks_) {
            min_tip_period_ticks_ = period_ticks;
        }
    }

    has_last_click_        = true;
    last_click_start_tick_ = burst_start_tick_;
    last_click_end_tick_   = burst_last_low_tick_;
    last_click_span_ticks_ = span_ticks;

    AnalyzerClickEvent ev{};
    ev.click_number  = physical_clicks_;
    ev.timestamp_ms  = floor_ms_from_ticks(burst_start_tick_, sample_hz_);
    ev.low_ms_x10    = ticks_to_ms_x10(span_ticks, sample_hz_);
    ev.bounce_ms_x10 = ticks_to_ms_x10(bounce_ticks, sample_hz_);
    ev.gap_ms_x10    = ticks_to_ms_x10(period_ticks, sample_hz_);
    ev.edge_count    = burst_edges_;
    ev.main_count    = current_main_count;
    push_click_event(ev);
}

void SignalAnalyzer::push_click_event(const AnalyzerClickEvent& ev) {
    if (ev_count_ < EVENT_QUEUE_CAPACITY) {
        event_queue_[ev_tail_] = ev;
        ev_tail_ = (ev_tail_ + 1u) % EVENT_QUEUE_CAPACITY;
        ++ev_count_;
    } else {
        // Drop oldest if consumer stalled so we never block capture
        event_queue_[ev_tail_] = ev;
        ev_tail_ = (ev_tail_ + 1u) % EVENT_QUEUE_CAPACITY;
        ev_head_ = ev_tail_;
    }
}

bool SignalAnalyzer::pop_click_event(AnalyzerClickEvent& out_event) {
    if (ev_count_ == 0) return false;
    out_event = event_queue_[ev_head_];
    ev_head_ = (ev_head_ + 1u) % EVENT_QUEUE_CAPACITY;
    --ev_count_;
    return true;
}

uint32_t SignalAnalyzer::duration_ms() const {
    return floor_ms_from_ticks(total_ticks_, sample_hz_);
}

void SignalAnalyzer::finish() {
    if (finished_) return;
    if (in_burst_) {
        finalize_burst(0);
        in_burst_ = false;
    }
    finished_ = true;
    compute_recommendations();
}

void SignalAnalyzer::compute_recommendations() {
    warn_no_clicks_        = (physical_clicks_ == 0);
    warn_glitch_tight_     = false;
    warn_rate_vs_rebound_  = false;
    warn_slow_drain_stuck_ = false;

    const uint32_t max_noise_ms  = ceil_ms_from_ticks(max_noise_spike_ticks_, sample_hz_);
    const uint32_t min_pulse_ms  = (min_low_ticks_ == UINT64_MAX) ? 0u : floor_ms_from_ticks(min_low_ticks_, sample_hz_);
    const uint32_t min_contig_ms = (min_contig_low_ticks_ == UINT64_MAX) ? 0u : floor_ms_from_ticks(min_contig_low_ticks_, sample_hz_);
    const uint32_t max_pulse_ms  = ceil_ms_from_ticks(max_low_ticks_, sample_hz_);
    const uint32_t max_bounce_ms = ceil_ms_from_ticks(max_bounce_ticks_, sample_hz_);
    const uint32_t max_reb_ms    = ceil_ms_from_ticks(max_rebound_offset_ticks_, sample_hz_);
    const uint32_t min_period_ms = (min_tip_period_ticks_ == UINT64_MAX) ? 0u : floor_ms_from_ticks(min_tip_period_ticks_, sample_hz_);

    // 1) GLITCH_FILTER_MS
    const uint8_t min_needed = static_cast<uint8_t>(std::min<uint32_t>(15u, std::max<uint32_t>(2u, max_noise_ms + 2u)));
    if (physical_clicks_ == 0) {
        rec_glitch_filter_ms_ = std::max<uint8_t>(GLITCH_FILTER_MS, min_needed);
    } else {
        uint32_t upper_pulse = (min_pulse_ms * 45u) / 100u;
        if (min_contig_ms > 0) {
            upper_pulse = std::min<uint32_t>(upper_pulse, (min_contig_ms * 60u) / 100u);
        }
        const uint8_t max_safe = static_cast<uint8_t>(std::clamp<uint32_t>(upper_pulse, 2u, 15u));
        if (min_needed <= max_safe) {
            uint8_t candidate = std::max<uint8_t>(5u, min_needed);
            if (candidate > max_safe) candidate = max_safe;
            if (candidate < min_needed) candidate = min_needed;
            rec_glitch_filter_ms_ = candidate;
        } else {
            rec_glitch_filter_ms_ = static_cast<uint8_t>((static_cast<uint32_t>(min_needed) + max_safe) / 2u);
            warn_glitch_tight_ = true;
        }
    }

    // 2) DEBOUNCE_MS
    uint32_t needed_debounce = 40u;
    if (max_bounce_ms > 0) {
        needed_debounce = std::max<uint32_t>(needed_debounce, max_bounce_ms + 25u);
    }
    if (max_reb_ms > 0) {
        needed_debounce = std::max<uint32_t>(needed_debounce, max_reb_ms + 20u);
    }
    needed_debounce = round_up_5(needed_debounce);

    if (min_period_ms == 0) {
        rec_debounce_ms_ = std::min<uint32_t>(250u, std::max<uint32_t>(DEBOUNCE_MS, needed_debounce));
    } else {
        const uint32_t max_safe_debounce = std::max<uint32_t>(15u, (min_period_ms * 75u) / 100u);
        if (needed_debounce <= max_safe_debounce) {
            uint32_t candidate = std::max<uint32_t>(DEBOUNCE_MS, needed_debounce);
            if (candidate > max_safe_debounce) {
                candidate = (needed_debounce + max_safe_debounce) / 2u;
                candidate = std::min<uint32_t>(max_safe_debounce, round_up_5(candidate));
            }
            if (candidate < needed_debounce) {
                candidate = needed_debounce;
            }
            rec_debounce_ms_ = std::min<uint32_t>(250u, candidate);
        } else {
            rec_debounce_ms_ = std::max<uint32_t>(15u, (needed_debounce + max_safe_debounce) / 2u);
            warn_rate_vs_rebound_ = true;
        }
    }

    // 3) DMA_BUF_SAMPLES (keep 32 ms unless peak tip period is very tight < 80 ms)
    if (min_period_ms > 0 && min_period_ms < 80u) {
        rec_dma_buf_samples_ = 16u;
    } else {
        rec_dma_buf_samples_ = DMA_BUF_SAMPLES;
    }

    // 4) SWITCH_STUCK_LOW_MS
    if (max_pulse_ms >= (SWITCH_STUCK_LOW_MS / 2u)) {
        const uint32_t scaled = ((max_pulse_ms * 2u + 4999u) / 5000u) * 5000u;
        rec_stuck_low_ms_ = std::max<uint32_t>(15000u, scaled);
        warn_slow_drain_stuck_ = true;
    } else {
        rec_stuck_low_ms_ = SWITCH_STUCK_LOW_MS;
    }

    // 5) Replay 1 ms stream through the main-firmware algorithm with recommended parameters
    rec_sim_ = simulate_main_filter_runs(runs_1ms_, rec_glitch_filter_ms_, rec_debounce_ms_, rec_stuck_low_ms_);
}

AnalyzerSignalReport SignalAnalyzer::build_report(uint16_t main_fw_count,
                                                  const PulseHealthInfo& main_health) const {
    AnalyzerSignalReport r{};
    r.duration_ms = duration_ms();
    r.sample_hz   = sample_hz_;
    r.channel     = channel_;
    r.gpio        = CHANNEL_GPIOS[channel_];

    r.physical_clicks     = physical_clicks_;
    r.rebound_events      = rebound_events_;
    r.noise_glitch_events = noise_glitch_events_;

    if (physical_clicks_ > 0) {
        r.min_low_ms_x10        = ticks_to_ms_x10(min_low_ticks_, sample_hz_);
        r.avg_low_ms_x10        = ticks_to_ms_x10(sum_low_ticks_ / physical_clicks_, sample_hz_);
        r.max_low_ms_x10        = ticks_to_ms_x10(max_low_ticks_, sample_hz_);
        r.min_contig_low_ms_x10 = ticks_to_ms_x10(min_contig_low_ticks_, sample_hz_);
        r.max_bounce_ms_x10     = ticks_to_ms_x10(max_bounce_ticks_, sample_hz_);
        r.max_internal_high_ms_x10 = ticks_to_ms_x10(max_internal_high_ticks_, sample_hz_);
        r.max_edges_per_click   = max_edges_per_click_;
    }

    r.max_noise_spike_ms_x10    = ticks_to_ms_x10(max_noise_spike_ticks_, sample_hz_);
    r.max_rebound_offset_ms_x10 = ticks_to_ms_x10(max_rebound_offset_ticks_, sample_hz_);

    if (min_tip_period_ticks_ != UINT64_MAX && min_tip_period_ticks_ > 0) {
        r.min_tip_period_ms_x10 = ticks_to_ms_x10(min_tip_period_ticks_, sample_hz_);
        r.max_tip_rate_hz_x10   = static_cast<uint32_t>((static_cast<uint64_t>(sample_hz_) * 10ULL + (min_tip_period_ticks_ / 2ULL)) /
                                                        min_tip_period_ticks_);
    }

    r.main_fw_clicks         = main_fw_count;
    r.main_fw_glitch_rejects = main_health.glitch_rejects[channel_];
    r.main_fw_bounce_rejects = main_health.bounce_rejects[channel_];
    r.main_fw_max_pulse_ms   = main_health.ch_max_pulse_ms[channel_];
    r.main_fw_stuck_low      = (main_health.stuck_mask & static_cast<uint16_t>(1u << channel_)) != 0;

    r.rec_glitch_filter_ms = rec_glitch_filter_ms_;
    r.rec_debounce_ms      = rec_debounce_ms_;
    r.rec_dma_buf_samples  = rec_dma_buf_samples_;
    r.rec_stuck_low_ms     = rec_stuck_low_ms_;

    r.rec_simulated_clicks = rec_sim_.accepted_clicks;
    r.rec_glitch_rejects   = rec_sim_.glitch_rejects;
    r.rec_bounce_rejects   = rec_sim_.bounce_rejects;
    r.rec_replay_complete  = replay_complete_;

    r.warn_no_clicks        = warn_no_clicks_;
    r.warn_glitch_tight     = warn_glitch_tight_;
    r.warn_rate_vs_rebound  = warn_rate_vs_rebound_;
    r.warn_slow_drain_stuck = warn_slow_drain_stuck_;
    r.warn_main_mismatch    = (main_fw_count != physical_clicks_);
    return r;
}

RecalibrationResult SignalAnalyzer::solve_for_actual_clicks(uint32_t actual_clicks) const {
    static constexpr std::array<uint8_t, 12> kGlitchCandidates = {
        1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 12, 15
    };
    static constexpr std::array<uint32_t, 22> kDebounceCandidates = {
        10, 15, 20, 25, 30, 35, 40, 45, 50, 60, 70,
        80, 90, 100, 110, 120, 140, 160, 180, 200, 220, 250
    };

    RecalibrationResult res{};
    res.replay_complete = replay_complete_;
    res.target_clicks   = actual_clicks;
    res.min_achievable  = UINT32_MAX;
    res.max_achievable  = 0;

    uint32_t grid[kGlitchCandidates.size()][kDebounceCandidates.size()]{};
    uint32_t best_diff = UINT32_MAX;
    size_t best_gi = 0;
    size_t best_di = 0;

    for (size_t gi = 0; gi < kGlitchCandidates.size(); ++gi) {
        for (size_t di = 0; di < kDebounceCandidates.size(); ++di) {
            const auto sim = simulate_main_filter_runs(
                runs_1ms_, kGlitchCandidates[gi], kDebounceCandidates[di], rec_stuck_low_ms_);
            grid[gi][di] = sim.accepted_clicks;
            if (sim.accepted_clicks < res.min_achievable) res.min_achievable = sim.accepted_clicks;
            if (sim.accepted_clicks > res.max_achievable) res.max_achievable = sim.accepted_clicks;

            const uint32_t diff = (sim.accepted_clicks >= actual_clicks)
                                  ? (sim.accepted_clicks - actual_clicks)
                                  : (actual_clicks - sim.accepted_clicks);
            if (diff < best_diff) {
                best_diff = diff;
                best_gi = gi;
                best_di = di;
            }
        }
    }

    if (res.min_achievable == UINT32_MAX) {
        res.min_achievable = 0;
    }

    if (best_diff != 0) {
        res.found_exact          = false;
        res.rec_glitch_filter_ms = kGlitchCandidates[best_gi];
        res.rec_debounce_ms      = kDebounceCandidates[best_di];
        res.simulated_clicks     = grid[best_gi][best_di];
        return res;
    }

    // Found exact matches: pick the widest safe debounce plateau and robust middle glitch value
    int best_score = -1;
    uint8_t chosen_g = kGlitchCandidates[best_gi];
    uint32_t chosen_d = kDebounceCandidates[best_di];
    uint32_t best_d_min = chosen_d;
    uint32_t best_d_max = chosen_d;

    for (size_t gi = 0; gi < kGlitchCandidates.size(); ++gi) {
        size_t di = 0;
        while (di < kDebounceCandidates.size()) {
            if (grid[gi][di] != actual_clicks) {
                ++di;
                continue;
            }
            size_t end_di = di;
            while (end_di + 1 < kDebounceCandidates.size() && grid[gi][end_di + 1] == actual_clicks) {
                ++end_di;
            }
            const uint32_t d_span = kDebounceCandidates[end_di] - kDebounceCandidates[di];
            // Count how many adjacent glitch values also match around (gi, mid_di)
            const size_t mid_di = (di + end_di) / 2u;
            int g_neighbors = 0;
            for (size_t g2 = 0; g2 < kGlitchCandidates.size(); ++g2) {
                if (grid[g2][mid_di] == actual_clicks) ++g_neighbors;
            }
            // Prefer wide debounce plateau, multiple valid glitch settings, and moderate glitch filter (>= 3 ms)
            int score = static_cast<int>(d_span) + (g_neighbors * 20);
            if (kGlitchCandidates[gi] >= 3 && kGlitchCandidates[gi] <= 8) score += 15;
            if (kGlitchCandidates[gi] == GLITCH_FILTER_MS) score += 5;

            if (score > best_score) {
                best_score = score;
                chosen_g   = kGlitchCandidates[gi];
                best_d_min = kDebounceCandidates[di];
                best_d_max = kDebounceCandidates[end_di];
                chosen_d   = round_up_5((best_d_min + best_d_max) / 2u);
                if (chosen_d < best_d_min) chosen_d = best_d_min;
                if (chosen_d > best_d_max) chosen_d = best_d_max;
            }
            di = end_di + 1u;
        }
    }

    // Refine GLITCH_FILTER_MS to middle of contiguous valid G band at chosen_d
    size_t chosen_di = 0;
    for (size_t di = 0; di < kDebounceCandidates.size(); ++di) {
        if (kDebounceCandidates[di] >= chosen_d) {
            chosen_di = di;
            break;
        }
    }
    uint8_t band_g_min = chosen_g;
    uint8_t band_g_max = chosen_g;
    for (size_t gi = 0; gi < kGlitchCandidates.size(); ++gi) {
        if (grid[gi][chosen_di] == actual_clicks) {
            if (kGlitchCandidates[gi] < band_g_min) band_g_min = kGlitchCandidates[gi];
            if (kGlitchCandidates[gi] > band_g_max) band_g_max = kGlitchCandidates[gi];
        }
    }
    const uint8_t mid_g = static_cast<uint8_t>((static_cast<uint32_t>(band_g_min) + band_g_max) / 2u);
    const auto final_sim = simulate_main_filter_runs(runs_1ms_, mid_g, chosen_d, rec_stuck_low_ms_);

    res.found_exact          = (final_sim.accepted_clicks == actual_clicks);
    res.rec_glitch_filter_ms = res.found_exact ? mid_g : chosen_g;
    res.rec_debounce_ms      = chosen_d;
    res.glitch_min_ms        = band_g_min;
    res.glitch_max_ms        = band_g_max;
    res.debounce_min_ms      = best_d_min;
    res.debounce_max_ms      = best_d_max;
    res.simulated_clicks     = res.found_exact ? final_sim.accepted_clicks : actual_clicks;
    return res;
}

} // namespace logger
