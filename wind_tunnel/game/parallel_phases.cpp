#include "wind_tunnel/game/parallel_phases.h"

#include <thread>

#include "moksha/shared/jobs/job_system.h"

#if defined(_M_X64) || defined(_M_IX86) || defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#define SAMPLES_CPU_RELAX() _mm_pause()
#elif defined(_M_ARM64)
#include <intrin.h>
#define SAMPLES_CPU_RELAX() __yield()
#elif defined(__aarch64__) || defined(__arm__)
#define SAMPLES_CPU_RELAX() __asm__ __volatile__("yield")
#else
#define SAMPLES_CPU_RELAX() ((void)0)
#endif

namespace {

// Spins this many times before giving the core away between checks; phases are short, so a wait rarely gets there.
constexpr uint32_t SPINS_BEFORE_YIELD = 4096;

}  // namespace

void Samples::ParallelPhases::Run(ME::Jobs::JobSystem* jobs, BodyFn inBody, void* inContext) {
    if (inBody == nullptr) {
        return;
    }
    uint32_t helperCount = jobs != nullptr ? jobs->GetWorkerCount() : 0;
    if (helperCount > MAX_PARTICIPANTS - 1) {
        helperCount = MAX_PARTICIPANTS - 1;
    }

    // Nothing runs from the last Run (its helpers were waited for), so plain resets are safe; Submit's lock publishes
    // them to the workers.
    for (Counter& claim : tileClaims) {
        claim.value.store(0, std::memory_order_relaxed);
    }
    for (uint32_t p = 0; p < usedPhases && p < MAX_PHASES; ++p) {
        phases[p].claimed.value.store(0, std::memory_order_relaxed);
        phases[p].finished.value.store(0, std::memory_order_relaxed);
    }
    body = inBody;
    context = inContext;
    count = helperCount + 1;

    ME::Jobs::JobCounter counter;
    for (uint32_t i = 1; i < count; ++i) {
        helpers[i].owner = this;
        helpers[i].index = i;
        // A refused job never runs, and one run inline does the whole body alone: either way the caller still finishes.
        jobs->Submit(&RunHelper, &helpers[i], &counter);
    }

    Participant self;
    self.owner = this;
    self.index = 0;
    self.count = count;
    body(context, self);
    usedPhases = self.phase;

    if (helperCount > 0) {
        jobs->Wait(counter);
    }
}

void Samples::ParallelPhases::RunAlone(BodyFn alone, void* aloneContext) {
    if (alone == nullptr) {
        return;
    }
    Participant self;
    alone(aloneContext, self);
}

void Samples::ParallelPhases::RunHelper(void* job) {
    const HelperJob* helper = static_cast<const HelperJob*>(job);
    ParallelPhases* owner = helper->owner;
    Participant self;
    self.owner = owner;
    self.index = helper->index;
    self.count = owner->count;
    owner->body(owner->context, self);
}

bool Samples::ParallelPhases::Claim(uint32_t phase, uint32_t tile) {
    // Phases end in a barrier, so a tile's value is at most phase (taken earlier) or phase + 1 (taken now).
    std::atomic<uint32_t>& claim = tileClaims[tile].value;
    uint32_t seen = claim.load(std::memory_order_relaxed);
    while (seen <= phase) {
        if (claim.compare_exchange_weak(seen, phase + 1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            phases[phase].claimed.value.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
    }
    return false;
}

bool Samples::ParallelPhases::IsAllClaimed(uint32_t phase, uint32_t tileCount) const {
    return phases[phase].claimed.value.load(std::memory_order_relaxed) >= tileCount;
}

void Samples::ParallelPhases::Finish(uint32_t phase) {
    phases[phase].finished.value.fetch_add(1, std::memory_order_release);
}

void Samples::ParallelPhases::WaitPhase(uint32_t phase, uint32_t tileCount) const {
    const std::atomic<uint32_t>& finished = phases[phase].finished.value;
    uint32_t spins = 0;
    while (finished.load(std::memory_order_acquire) < tileCount) {
        if (spins < SPINS_BEFORE_YIELD) {
            ++spins;
            SAMPLES_CPU_RELAX();
        } else {
            std::this_thread::yield();
        }
    }
}
