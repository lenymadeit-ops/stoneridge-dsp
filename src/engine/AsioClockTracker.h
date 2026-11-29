#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>

namespace stoneridge {

// Overflow-safe conversion from QPC ticks to nanoseconds.
// Avoids 64-bit overflow of (ticks * 1e9) which otherwise wraps after ~30.7 min at 10 MHz QPC.
inline uint64_t QpcTicksToNs(uint64_t ticks, uint64_t freq) noexcept {
    if (freq == 0) return 0;
    const uint64_t sec = ticks / freq;
    const uint64_t rem = ticks % freq;
    return sec * 1000000000ULL + (rem * 1000000000ULL) / freq;
}

// Lock-free, real-time-safe ASIO2 sample position & systemTime tracker.
// - Anchors systemTime to Windows timeGetTime() * 1e6 at stream start (Steinberg ASIO2 Windows spec)
//   while advancing with 100-ns QPC precision and zero 64-bit overflow.
// - Publishes (samplePos, qpc, systemTimeNs) atomically via seqlock (zero torn reads).
// - Smoothly interpolates sub-block sample position in QueryPosition() up to 1 buffer period,
//   clamped strictly monotonic non-decreasing so FL Studio "Playback tracking = Driver" never
//   stutters, lags, or jumps backwards under USB WDM-KS IRP jitter.
class AsioClockTracker {
public:
    void Start(double sampleRate, uint32_t bufferSize, uint64_t qpcFreq,
               uint64_t startQpc, uint32_t startTimeGetTimeMs) noexcept {
        m_sampleRate    = (sampleRate > 1000.0) ? sampleRate : 44100.0;
        m_bufferSize    = (bufferSize > 0u) ? bufferSize : 128u;
        m_qpcFreq       = (qpcFreq > 0u) ? qpcFreq : 10000000ULL;
        m_startQpc      = startQpc;
        m_startSystemNs = static_cast<uint64_t>(startTimeGetTimeMs) * 1000000ULL;
        m_blockPeriodNs = static_cast<uint64_t>((static_cast<double>(m_bufferSize) * 1.0e9) / m_sampleRate + 0.5);

        PublishAnchor(0ULL, startQpc, m_startSystemNs);
        m_lastReportedSamples.store(0ULL, std::memory_order_release);
        m_lastReportedNs.store(m_startSystemNs, std::memory_order_release);
        m_active.store(true, std::memory_order_release);
    }

    void Stop() noexcept {
        m_active.store(false, std::memory_order_release);
    }

    // Called on the real-time audio thread at the start of each ASIO buffer block.
    // Returns the overflow-safe, timeGetTime()-anchored systemTime (ns) for bufferSwitchTimeInfo.
    uint64_t OnBlockStart(uint64_t blockSamplePos, uint64_t wakeQpc) noexcept {
        const uint64_t deltaTicks = (wakeQpc >= m_startQpc) ? (wakeQpc - m_startQpc) : 0ULL;
        const uint64_t nowNs = m_startSystemNs + QpcTicksToNs(deltaTicks, m_qpcFreq);
        PublishAnchor(blockSamplePos, wakeQpc, nowNs);
        return nowNs;
    }

    // Called from any host thread (e.g. FL Studio Driver playback tracker or inside bufferSwitch).
    void QueryPosition(uint64_t nowQpc, uint64_t& outSamples, uint64_t& outSystemTimeNs) const noexcept {
        uint64_t aSamples = 0;
        uint64_t aQpc = 0;
        uint64_t aNs = 0;
        ReadAnchor(aSamples, aQpc, aNs);

        if (!m_active.load(std::memory_order_acquire)) {
            outSamples      = aSamples;
            outSystemTimeNs = aNs;
            return;
        }

        const uint64_t elapsedTicks = (nowQpc >= aQpc) ? (nowQpc - aQpc) : 0ULL;
        const uint64_t elapsedNs    = QpcTicksToNs(elapsedTicks, m_qpcFreq);
        const uint64_t clampedNs    = std::min(elapsedNs, m_blockPeriodNs);

        const uint64_t interpDelta = std::min<uint64_t>(
            static_cast<uint64_t>(m_bufferSize),
            static_cast<uint64_t>((static_cast<double>(clampedNs) * m_sampleRate) * 1.0e-9));

        const uint64_t candSamples = aSamples + interpDelta;
        const uint64_t candNs      = aNs + clampedNs;

        // Enforce strict monotonic non-decreasing position & timestamp
        outSamples      = AdvanceMonotonic(m_lastReportedSamples, candSamples);
        outSystemTimeNs = AdvanceMonotonic(m_lastReportedNs, candNs);
    }

private:
    void PublishAnchor(uint64_t samples, uint64_t qpc, uint64_t sysNs) noexcept {
        const uint64_t seq = m_seq.load(std::memory_order_relaxed);
        m_seq.store(seq + 1ULL, std::memory_order_release);
        m_anchorSamples.store(samples, std::memory_order_relaxed);
        m_anchorQpc.store(qpc, std::memory_order_relaxed);
        m_anchorNs.store(sysNs, std::memory_order_relaxed);
        m_seq.store(seq + 2ULL, std::memory_order_release);
    }

    void ReadAnchor(uint64_t& outSamples, uint64_t& outQpc, uint64_t& outNs) const noexcept {
        for (uint32_t attempt = 0; attempt < 64u; ++attempt) {
            const uint64_t s1 = m_seq.load(std::memory_order_acquire);
            if ((s1 & 1ULL) != 0ULL) continue;
            const uint64_t samples = m_anchorSamples.load(std::memory_order_relaxed);
            const uint64_t qpc     = m_anchorQpc.load(std::memory_order_relaxed);
            const uint64_t ns      = m_anchorNs.load(std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_acquire);
            const uint64_t s2 = m_seq.load(std::memory_order_relaxed);
            if (s1 == s2) {
                outSamples = samples;
                outQpc     = qpc;
                outNs      = ns;
                return;
            }
        }
        outSamples = m_anchorSamples.load(std::memory_order_acquire);
        outQpc     = m_anchorQpc.load(std::memory_order_acquire);
        outNs      = m_anchorNs.load(std::memory_order_acquire);
    }

    static uint64_t AdvanceMonotonic(std::atomic<uint64_t>& highWater, uint64_t candidate) noexcept {
        uint64_t prev = highWater.load(std::memory_order_relaxed);
        while (candidate > prev) {
            if (highWater.compare_exchange_weak(prev, candidate, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                return candidate;
            }
        }
        return prev;
    }

    double   m_sampleRate    = 44100.0;
    uint32_t m_bufferSize    = 128u;
    uint64_t m_qpcFreq       = 10000000ULL;
    uint64_t m_startQpc      = 0ULL;
    uint64_t m_startSystemNs = 0ULL;
    uint64_t m_blockPeriodNs = 2902494ULL;

    std::atomic<bool>     m_active{false};
    std::atomic<uint64_t> m_seq{0};
    std::atomic<uint64_t> m_anchorSamples{0};
    std::atomic<uint64_t> m_anchorQpc{0};
    std::atomic<uint64_t> m_anchorNs{0};

    mutable std::atomic<uint64_t> m_lastReportedSamples{0};
    mutable std::atomic<uint64_t> m_lastReportedNs{0};
};

} // namespace stoneridge
