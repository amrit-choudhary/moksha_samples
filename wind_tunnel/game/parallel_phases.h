/**
 * Parallel phases: runs one body on the caller and on every frame worker of the engine's job system at once. The body
 * calls Phase() for each part of its work, split into tiles, and nobody leaves a phase before all its tiles are done.
 * ParallelFor wakes sleeping workers on every call, which costs more than a short phase; here the workers are woken
 * once and spin between phases, so a fluid step's ~90 phases cost one wake-up. Any participant may run any tile (each
 * tries its own first, for its cache), so the caller finishes alone if no worker comes: 0 workers, web, or a busy pool.
 * Results don't depend on the thread count when a tile's work depends only on its index.
 */

#pragma once

#include <atomic>
#include <cassert>
#include <cstdint>

namespace ME::Jobs {
class JobSystem;
}

namespace Samples {

class ParallelPhases {
   public:
    class Participant;

    // The work every participant runs: the same Phase() calls in the same order on each.
    using BodyFn = void (*)(void* context, Participant& self);

    static constexpr uint32_t MAX_PARTICIPANTS = 32;  // the caller plus up to 31 workers (the engine allows 16)
    static constexpr uint32_t MAX_PHASES = 192;       // Phase() calls per Run
    static constexpr uint32_t MAX_TILES = 64;         // tiles per phase

    class Participant {
       public:
        // Runs work(tile, tileCount) once for every tile in [0, tileCount), spread over the participants, and returns
        // once all are done. tileCount 1 is a serial phase. Every participant must make the same calls in order.
        template <typename Work>
        void Phase(uint32_t tileCount, Work&& work);

        // Threads in this Run, the caller included: a good tile count for evenly spread work.
        uint32_t GetCount() const {
            return count;
        }

       private:
        friend class ParallelPhases;

        ParallelPhases* owner = nullptr;  // null = alone: every tile runs here, nothing to wait for
        uint32_t index = 0;
        uint32_t count = 1;
        uint32_t phase = 0;
    };

    ParallelPhases() = default;
    ParallelPhases(const ParallelPhases&) = delete;
    ParallelPhases& operator=(const ParallelPhases&) = delete;

    // Runs body on the caller and on every frame worker of jobs (null: the caller alone); returns when all are done.
    // Only the job system's owner thread may call it, and the body must not submit jobs.
    void Run(ME::Jobs::JobSystem* jobs, BodyFn body, void* context);

    // Same as Run with object->Method(self).
    template <typename T, void (T::*Method)(Participant&)>
    void Run(ME::Jobs::JobSystem* jobs, T* object) {
        Run(jobs, &MemberThunk<T, Method>, object);
    }

    // Runs body on the caller alone, with no ParallelPhases needed.
    static void RunAlone(BodyFn body, void* context);

    template <typename T, void (T::*Method)(Participant&)>
    static void RunAlone(T* object) {
        RunAlone(&MemberThunk<T, Method>, object);
    }

   private:
    // Each counter on its own cache line, so threads polling one don't slow down those writing another.
    class alignas(64) Counter {
       public:
        std::atomic<uint32_t> value{0};
    };

    class PhaseState {
       public:
        Counter claimed;   // tiles taken
        Counter finished;  // tiles done
    };

    class HelperJob {
       public:
        ParallelPhases* owner = nullptr;
        uint32_t index = 0;
    };

    template <typename T, void (T::*Method)(Participant&)>
    static void MemberThunk(void* object, Participant& self) {
        (static_cast<T*>(object)->*Method)(self);
    }

    static void RunHelper(void* job);

    // Takes tile for phase; false if another participant has it.
    bool Claim(uint32_t phase, uint32_t tile);
    bool IsAllClaimed(uint32_t phase, uint32_t tileCount) const;
    void Finish(uint32_t phase);
    void WaitPhase(uint32_t phase, uint32_t tileCount) const;

    BodyFn body = nullptr;
    void* context = nullptr;
    uint32_t count = 1;
    uint32_t usedPhases = MAX_PHASES;  // phases the last Run used, reset by the next one

    Counter tileClaims[MAX_TILES];  // per tile: 1 + the last phase that took it
    PhaseState phases[MAX_PHASES];
    HelperJob helpers[MAX_PARTICIPANTS];
};

template <typename Work>
void ParallelPhases::Participant::Phase(uint32_t tileCount, Work&& work) {
    if (tileCount == 0) {
        tileCount = 1;
    }
    assert(tileCount <= MAX_TILES);
    if (owner == nullptr) {
        for (uint32_t tile = 0; tile < tileCount; ++tile) {
            work(tile, tileCount);
        }
        return;
    }

    const uint32_t current = phase++;
    assert(current < MAX_PHASES);

    // The tile matching this participant's share first, so a thread keeps the same data phase after phase.
    const uint32_t first = static_cast<uint32_t>((static_cast<uint64_t>(index) * tileCount) / count);
    for (uint32_t k = 0; k < tileCount; ++k) {
        uint32_t tile = first + k;
        if (tile >= tileCount) {
            tile -= tileCount;
        }
        if (k > 0 && owner->IsAllClaimed(current, tileCount)) {
            break;
        }
        if (owner->Claim(current, tile)) {
            work(tile, tileCount);
            owner->Finish(current);
        }
    }
    owner->WaitPhase(current, tileCount);
}

}  // namespace Samples
