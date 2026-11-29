#include "PluginProcessor.h"
#include "PluginEditor.h"

#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <thread>

#if JUCE_WINDOWS
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
 #endif
 #include <windows.h>
#elif JUCE_MAC || JUCE_IOS
 #include <dispatch/dispatch.h>
#else
 #include <semaphore.h>
 #include <ctime>
#endif

namespace
{
float toDb (float x) { return x > 1.0e-6f ? 20.0f * std::log10 (x) : -120.0f; }
} // namespace

AbleAecProcessor::AbleAecProcessor()
    : AudioProcessor (BusesProperties()
                          .withInput ("Input", juce::AudioChannelSet::stereo(), true)
                          .withOutput ("Output", juce::AudioChannelSet::stereo(), true)
                          .withInput ("Sidechain", juce::AudioChannelSet::stereo(), true)),
      apvts (*this, nullptr, "AbleAEC", createLayout())
{
    pFilterLen = apvts.getRawParameterValue ("filterLen");
    pStep = apvts.getRawParameterValue ("step");
    pRefDelay = apvts.getRawParameterValue ("refDelay");
    pResAmount = apvts.getRawParameterValue ("resAmount");
    pResFloor = apvts.getRawParameterValue ("resFloor");
    pFreeze = apvts.getRawParameterValue ("freeze");
    pMode = apvts.getRawParameterValue ("mode");
    pBypass = apvts.getRawParameterValue ("aecOff");
    pAuto = apvts.getRawParameterValue ("auto");
    pLatency = apvts.getRawParameterValue ("latency");
    pRefMode = apvts.getRawParameterValue ("refMode");
    pSmooth = apvts.getRawParameterValue ("smooth");

    resetMidiMap();
    reloadUserPresets();
}

juce::AudioProcessorValueTreeState::ParameterLayout AbleAecProcessor::createLayout()
{
    using namespace juce;
    AudioProcessorValueTreeState::ParameterLayout l;

    auto ms = [] (float v, int) { return String (v, 0) + " ms"; };
    auto db = [] (float v, int) { return String (v, 0) + " dB"; };
    auto pct = [] (float v, int) { return String (juce::roundToInt (v * 100.0f)) + " %"; };

    l.add (std::make_unique<AudioParameterFloat> (ParameterID { "filterLen", 1 }, "Filter Length",
                                                  NormalisableRange<float> (20.0f, kMaxFilterMs, 1.0f, 0.6f), 250.0f,
                                                  AudioParameterFloatAttributes().withStringFromValueFunction (ms)));
    l.add (std::make_unique<AudioParameterFloat> (ParameterID { "step", 1 }, "Adapt Speed",
                                                  NormalisableRange<float> (0.05f, 1.0f, 0.01f), 0.5f,
                                                  AudioParameterFloatAttributes().withStringFromValueFunction (pct)));
    l.add (std::make_unique<AudioParameterFloat> (ParameterID { "refDelay", 1 }, "Ref Delay",
                                                  NormalisableRange<float> (0.0f, kMaxRefDelayMs, 0.1f, 0.5f), 0.0f,
                                                  AudioParameterFloatAttributes().withStringFromValueFunction (ms)));
    l.add (std::make_unique<AudioParameterFloat> (ParameterID { "resAmount", 1 }, "Residual Suppression",
                                                  NormalisableRange<float> (0.0f, 1.0f, 0.01f), 0.2f,
                                                  AudioParameterFloatAttributes().withStringFromValueFunction (pct)));
    l.add (std::make_unique<AudioParameterFloat> (ParameterID { "resFloor", 1 }, "Suppression Floor",
                                                  NormalisableRange<float> (-60.0f, 0.0f, 1.0f), -18.0f,
                                                  AudioParameterFloatAttributes().withStringFromValueFunction (db)));
    l.add (std::make_unique<AudioParameterBool> (ParameterID { "freeze", 1 }, "Freeze Adaptation", false));
    l.add (std::make_unique<AudioParameterChoice> (ParameterID { "mode", 1 }, "Output",
                                                   StringArray { "Clean", "Linear AEC only", "Echo estimate", "Raw mic" }, 0));
    l.add (std::make_unique<AudioParameterBool> (ParameterID { "aecOff", 1 }, "AEC Off", false));
    l.add (std::make_unique<AudioParameterBool> (ParameterID { "auto", 1 }, "Auto", false));
    l.add (std::make_unique<AudioParameterChoice> (ParameterID { "latency", 1 }, "Latency",
                                                   StringArray { "Quality (~21 ms)", "Low (~11 ms)" }, 0));
    l.add (std::make_unique<AudioParameterChoice> (ParameterID { "refMode", 1 }, "Reference",
                                                   StringArray { "Stereo (L/R)", "Mono (L+R)" }, 0));
    // spread each hop's work over the next hop on a worker thread (+1 hop latency, no CPU peaks)
    l.add (std::make_unique<AudioParameterBool> (ParameterID { "smooth", 1 }, "CPU Smoothing", false));
    return l;
}

bool AbleAecProcessor::isBusesLayoutSupported (const BusesLayout& layouts) const
{
    const auto in = layouts.getMainInputChannelSet();
    const auto out = layouts.getMainOutputChannelSet();
    if (in != out) return false;
    if (in != juce::AudioChannelSet::mono() && in != juce::AudioChannelSet::stereo()) return false;

    if (layouts.inputBuses.size() > 1)
    {
        const auto sc = layouts.getChannelSet (true, 1);
        if (! sc.isDisabled() && sc != juce::AudioChannelSet::mono() && sc != juce::AudioChannelSet::stereo())
            return false;
    }
    return true;
}

//==============================================================================
// CPU smoothing worker. The audio thread hands a hop over by setting its job to 'pending' and
// posting a semaphore (lock-free on every platform: a futex, dispatch_semaphore or a kernel
// semaphore; no mutex is ever taken on the audio thread). The worker runs pending jobs and marks
// them 'done'. The audio thread collects a hop's result one hop later; if the worker has not
// started it yet, the audio thread takes the job and runs it itself.

class AbleAecProcessor::Worker final : public juce::Thread
{
public:
    explicit Worker (AbleAecProcessor& p) : juce::Thread ("AbleAEC smoothing"), owner (p)
    {
       #if JUCE_WINDOWS
        sem = CreateSemaphoreW (nullptr, 0, 1 << 30, nullptr);
       #elif JUCE_MAC || JUCE_IOS
        sem = dispatch_semaphore_create (0);
       #else
        sem_init (&sem, 0, 0);
       #endif
    }

    ~Worker() override
    {
        stop();
       #if JUCE_WINDOWS
        CloseHandle (sem);
       #elif JUCE_MAC || JUCE_IOS
        #if ! __has_feature(objc_arc)
        dispatch_release (sem);
        #endif
       #else
        sem_destroy (&sem);
       #endif
    }

    // High, but not real-time, priority: the worker has a whole hop (5-11 ms) for ~1 ms of work,
    // so it must never preempt the host's audio threads (a real-time worker sharing a core with
    // the audio thread would cause the very dropouts it is meant to prevent). If it is starved
    // anyway, the audio thread runs the hop itself (see waitForJob).
    void start() { startThread (juce::Thread::Priority::highest); }

    void stop()
    {
        signalThreadShouldExit();
        post();
        stopThread (5000);
    }

    void post() noexcept // audio thread
    {
       #if JUCE_WINDOWS
        ReleaseSemaphore (sem, 1, nullptr);
       #elif JUCE_MAC || JUCE_IOS
        dispatch_semaphore_signal (sem);
       #else
        sem_post (&sem);
       #endif
    }

    void run() override
    {
        juce::ScopedNoDenormals noDenormals; // same floating-point mode as the audio thread: same results
        while (! threadShouldExit())
        {
            waitForPost (100);
            for (bool any = true; any && ! threadShouldExit();)
            {
                any = false;
                for (auto& p : owner.pipes)
                {
                    int expected = HopJob::pending;
                    if (p.job.state.compare_exchange_strong (expected, HopJob::running, std::memory_order_acq_rel))
                    {
                        runJob (p.job);
                        p.job.state.store (HopJob::done, std::memory_order_release);
                        any = true;
                    }
                }
            }
        }
    }

private:
    void waitForPost (int ms) noexcept
    {
       #if JUCE_WINDOWS
        WaitForSingleObject (sem, (DWORD) ms);
       #elif JUCE_MAC || JUCE_IOS
        dispatch_semaphore_wait (sem, dispatch_time (DISPATCH_TIME_NOW, (int64_t) ms * 1000000));
       #else
        timespec ts {};
        clock_gettime (CLOCK_REALTIME, &ts);
        ts.tv_nsec += (long) ms * 1000000L;
        ts.tv_sec += ts.tv_nsec / 1000000000L;
        ts.tv_nsec %= 1000000000L;
        while (sem_timedwait (&sem, &ts) != 0 && errno == EINTR) {}
       #endif
    }

    AbleAecProcessor& owner;
   #if JUCE_WINDOWS
    HANDLE sem = nullptr;
   #elif JUCE_MAC || JUCE_IOS
    dispatch_semaphore_t sem = nullptr;
   #else
    sem_t sem {};
   #endif
};

AbleAecProcessor::~AbleAecProcessor()
{
    stopWorker();
}

void AbleAecProcessor::stopWorker()
{
    if (worker != nullptr)
        worker->stop();
    worker.reset();
    // nothing runs any more: every slot is free
    for (auto& p : pipes)
    {
        p.job.state.store (HopJob::idle);
        p.inFlight = p.stale = false;
    }
}

void AbleAecProcessor::releaseResources()
{
    stopWorker();
}

void AbleAecProcessor::prepareToPlay (double sampleRate, int samplesPerBlock)
{
    stopWorker(); // the cores are about to be re-prepared

    currentSampleRate = sampleRate;
    int maxB = 0;
    for (int m = 0; m < kNumLatencyModes; ++m)
    {
        const int b = ableaec::AecCore::blockSizeFor (sampleRate, m == 1);
        maxB = juce::jmax (maxB, b);
        for (auto& c : cores[(size_t) m])
        {
            c.prepare (sampleRate, kMaxFilterMs, b, ableaec::AecCore::kMaxRefs,
                       ableaec::AecCore::partitionSizeFor (sampleRate, m == 1));
            c.setSettings (readSettings());
        }
    }
    for (auto& p : pipes)
    {
        for (auto* v : { &p.micIn, &p.outFifo, &p.job.micBuf, &p.job.outBuf }) v->assign ((size_t) maxB, 0.0f);
        for (auto& v : p.refIn) v.assign ((size_t) maxB, 0.0f);
        for (auto& v : p.job.refBuf) v.assign ((size_t) maxB, 0.0f);
    }

    const auto delayLen = (size_t) std::ceil (kMaxRefDelayMs * 0.001 * sampleRate) + 2;
    for (auto& v : refDelayLine) v.assign (delayLen, 0.0f);
    refDelayWrite = 0;

    // how long the audio thread may wait for a late worker before giving the hop up:
    // a quarter of a host block, at least 0.1 ms
    const double blockSec = juce::jmax (1, samplesPerBlock) / juce::jmax (1.0, sampleRate);
    spinLimitTicks = (juce::int64) ((double) juce::Time::getHighResolutionTicksPerSecond() * juce::jmax (1.0e-4, 0.25 * blockSec));

    activeRefs = 2;
    activeMode = -1;
    reconfigure (juce::jlimit (0, kNumLatencyModes - 1, (int) pLatency->load()), pSmooth->load() > 0.5f);

    worker = std::make_unique<Worker> (*this);
    worker->start();
}

// Latency mode or CPU smoothing changed (or prepareToPlay): start over with empty FIFOs and
// fresh cores. A job still running on the worker is left to finish and its result dropped.
void AbleAecProcessor::reconfigure (int mode, bool smooth) noexcept
{
    activeMode = mode;
    smoothActive = smooth;
    B = cores[(size_t) mode][0].getBlockSize();
    for (int ch = 0; ch < kMaxChannels; ++ch)
    {
        auto& p = pipes[(size_t) ch];
        std::fill (p.micIn.begin(), p.micIn.end(), 0.0f);
        std::fill (p.outFifo.begin(), p.outFifo.end(), 0.0f);
        for (auto& v : p.refIn) std::fill (v.begin(), v.end(), 0.0f);
        p.pos = ch == 0 ? 0 : B / 2; // stagger: channel 1's hop ends half a hop after channel 0's
        p.pendingFullReset = true;   // cores are reset by their next job (only jobs touch cores)
        p.linked = true;
        p.differs = false;
        p.outFromCh0 = false;
        if (p.inFlight)
        {
            int expected = HopJob::pending;
            if (! p.job.state.compare_exchange_strong (expected, HopJob::idle, std::memory_order_acq_rel))
                p.stale = true; // running or done: freed by hopEnd once done
            p.inFlight = false;
        }
    }

    // B samples of FIFO + B samples inside AecCore (+ B samples on the worker)
    const int latency = (smooth ? 3 : 2) * B;
    setLatencySamples (latency);
    meters.latencySamples.store (latency);
}

ableaec::AecSettings AbleAecProcessor::readSettings() const noexcept
{
    ableaec::AecSettings s;
    s.filterLengthMs = pFilterLen->load();
    s.stepSize = pStep->load();
    s.resAmount = pResAmount->load();
    s.resFloorDb = pResFloor->load();
    s.freeze = pFreeze->load() > 0.5f;
    s.autoTune = pAuto->load() > 0.5f;
    s.mode = pBypass->load() > 0.5f ? ableaec::OutputMode::RawMic
                                    : (ableaec::OutputMode) juce::jlimit (0, 3, (int) pMode->load());
    return s;
}

void AbleAecProcessor::processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi)
{
    juce::ScopedNoDenormals noDenormals;

    handleMidi (midi);
    midi.clear();
    if (wrapperType == wrapperType_Standalone)
        applyInputRouting (buffer);

    const int wantedMode = juce::jlimit (0, kNumLatencyModes - 1, (int) pLatency->load());
    const bool wantedSmooth = pSmooth->load() > 0.5f;
    if (wantedMode != activeMode || wantedSmooth != smoothActive)
        reconfigure (wantedMode, wantedSmooth);

    if (resetRequested.exchange (false))
        for (auto& p : pipes) p.pendingResetFilter = true;

    blockSettings = readSettings();

    auto mainIn = getBusBuffer (buffer, true, 0);
    auto mainOut = getBusBuffer (buffer, false, 0);
    const int numMic = juce::jmin (kMaxChannels, mainIn.getNumChannels());
    const int numSamples = buffer.getNumSamples();

    const float* sc[2] = { nullptr, nullptr };
    int numSc = 0;
    if (getBusCount (true) > 1 && getBus (true, 1) != nullptr && getBus (true, 1)->isEnabled())
    {
        auto scBuf = getBusBuffer (buffer, true, 1);
        numSc = juce::jmin (2, scBuf.getNumChannels());
        for (int c = 0; c < numSc; ++c) sc[c] = scBuf.getReadPointer (c);
    }
    meters.sidechainConnected.store (numSc > 0);

    // stereo reference when the sidechain is stereo and the user did not ask for a mono sum
    activeRefs = (numSc >= 2 && pRefMode->load() < 0.5f) ? 2 : 1;
    meters.refChannels.store (numSc > 0 ? activeRefs : 0);

    const int delayLen = (int) refDelayLine[0].size();
    const int refDelaySamples = juce::jlimit (0, delayLen - 1,
                                              (int) std::lround (pRefDelay->load() * 0.001 * currentSampleRate));

    const float* inPtr[kMaxChannels] {};
    float* outPtr[kMaxChannels] {};
    for (int c = 0; c < numMic; ++c)
    {
        inPtr[c] = mainIn.getReadPointer (c);
        outPtr[c] = mainOut.getWritePointer (c);
    }
    auto& p0 = pipes[0];
    auto& p1 = pipes[1];

    for (int i = 0; i < numSamples; ++i)
    {
        // reference channels (stereo, or mono sum), then the optional delay
        float r[2] = { 0.0f, 0.0f };
        if (activeRefs == 2)
        {
            r[0] = sc[0][i];
            r[1] = sc[1][i];
        }
        else
        {
            for (int c = 0; c < numSc; ++c) r[0] += sc[c][i];
            if (numSc > 1) r[0] *= 1.0f / (float) numSc;
        }

        int readIdx = refDelayWrite - refDelaySamples;
        if (readIdx < 0) readIdx += delayLen;
        for (int c = 0; c < activeRefs; ++c)
        {
            refDelayLine[(size_t) c][(size_t) refDelayWrite] = r[c];
            const float rd = refDelayLine[(size_t) c][(size_t) readIdx];
            for (int ch = 0; ch < numMic; ++ch)
                pipes[(size_t) ch].refIn[(size_t) c][(size_t) pipes[(size_t) ch].pos] = rd;
            refPeakAcc = juce::jmax (refPeakAcc, std::abs (r[c]));
        }
        if (++refDelayWrite >= delayLen) refDelayWrite = 0;

        const float m0 = inPtr[0][i];
        p0.micIn[(size_t) p0.pos] = m0;
        micPeakAcc = juce::jmax (micPeakAcc, std::abs (m0));
        const float o0 = p0.outFifo[(size_t) p0.pos];
        outPtr[0][i] = o0;
        outPeakAcc = juce::jmax (outPeakAcc, std::abs (o0));

        if (numMic == 2)
        {
            const float m1 = inPtr[1][i];
            p1.micIn[(size_t) p1.pos] = m1;
            micPeakAcc = juce::jmax (micPeakAcc, std::abs (m1));
            std::uint32_t b0, b1; // bitwise, as memcmp would
            std::memcpy (&b0, &m0, sizeof (b0));
            std::memcpy (&b1, &m1, sizeof (b1));
            p1.differs |= b0 != b1;
            const float o1 = p1.outFromCh0 ? o0 : p1.outFifo[(size_t) p1.pos];
            outPtr[1][i] = o1;
            outPeakAcc = juce::jmax (outPeakAcc, std::abs (o1));
            if (++p1.pos == B)
            {
                hopEnd (1);
                p1.pos = 0;
            }
        }
        if (++p0.pos == B)
        {
            hopEnd (0);
            p0.pos = 0;
        }
    }

    // Smoothing off: spread the deferred part of each core's last hop (adaptation for the next
    // hop) evenly over the host blocks until that channel's next hop. beginBlock() finishes
    // anything left over, so the output is identical to calling processBlock() per hop.
    if (! smoothActive)
    {
        for (int ch = 0; ch < numMic; ++ch)
        {
            auto& p = pipes[(size_t) ch];
            if ((p.linked && ch == 1) || p.stale) // stale: the worker may still be using this core
                continue;
            auto& core = cores[(size_t) activeMode][(size_t) ch];
            const float work = core.getDeferredWork();
            if (work <= 0.0f)
                continue;
            const int blocksLeft = juce::jmax (1, (B - p.pos + numSamples - 1) / juce::jmax (1, numSamples));
            core.continueBlock (work / (float) blocksLeft);
        }
    }

    // any extra output channels (should not happen with the supported layouts)
    for (int c = numMic; c < mainOut.getNumChannels(); ++c)
        mainOut.clear (c, 0, numSamples);
}

void AbleAecProcessor::runJob (HopJob& j, bool split) noexcept
{
    if (j.linked)
        return;
    auto& core = *j.core;
    if (j.fullReset) core.reset();
    if (core.getNumRefs() != j.numRefs) core.setActiveRefs (j.numRefs);
    if (j.resetFilter) core.resetFilter();
    core.setSettings (j.settings);
    if (split)
        core.beginBlock (j.refs, j.mic, j.out); // the rest is spread over the next host blocks
    else
        core.processBlock (j.refs, j.mic, j.out);

    j.erleDb = core.getErleDb();
    j.echoDelayMs = core.getEchoDelayMs();
    j.leakage = core.getLeakage();
    j.converged = core.isConverged();
    j.effFilterMs = core.getEffectiveFilterLengthMs();
    j.effRes = core.getEffectiveResAmount();
    j.effFloorDb = core.getEffectiveResFloorDb();
    j.echoPresent = core.isEchoPresent();
}

// Smoothing: get the previous hop's result. Returns false if the worker is still busy with it
// after the bounded wait (real time) - the hop is then given up. Offline the wait is unbounded.
bool AbleAecProcessor::waitForJob (HopJob& j) noexcept
{
    int st = j.state.load (std::memory_order_acquire);
    if (st == HopJob::pending && j.state.compare_exchange_strong (st, HopJob::running, std::memory_order_acq_rel))
    {
        runJob (j); // the worker has not started it: do it here (same result, the old cost)
        j.state.store (HopJob::done, std::memory_order_relaxed);
        return true;
    }
    if (st == HopJob::done)
        return true;

    const bool offline = isNonRealtime();
    const auto deadline = juce::Time::getHighResolutionTicks() + spinLimitTicks;
    for (int n = 0;; ++n)
    {
        if (j.state.load (std::memory_order_acquire) == HopJob::done)
            return true;
        if (offline)
        {
            if ((n & 63) == 63) std::this_thread::yield();
        }
        else if (juce::Time::getHighResolutionTicks() > deadline)
            return false;
    }
}

void AbleAecProcessor::hopEnd (int ch) noexcept
{
    auto& p = pipes[(size_t) ch];
    auto& j = p.job;

    // channel 1 of a mono mic on a stereo track (L == R): channel 0 does the work, copy it
    bool linked = false;
    if (ch == 1)
    {
        linked = ! p.differs;
        p.differs = false;
        if (p.linked && ! linked)
            p.pendingFullReset = true; // channel 1 was idle, start it fresh
        p.linked = linked;
    }

    // a dropped job still running from before: the slot is free again once it is done
    if (p.stale && j.state.load (std::memory_order_acquire) == HopJob::done)
    {
        j.state.store (HopJob::idle, std::memory_order_relaxed);
        p.stale = false;
    }

    auto fillJob = [&] (bool own)
    {
        j.core = &cores[(size_t) activeMode][(size_t) ch];
        j.settings = blockSettings;
        j.numRefs = activeRefs;
        j.linked = linked;
        if (! linked)
        {
            j.fullReset = p.pendingFullReset;
            j.resetFilter = p.pendingResetFilter;
            p.pendingFullReset = p.pendingResetFilter = false;
        }
        if (own) // hand the input over by swapping buffers (no copy, no allocation)
        {
            std::swap (p.micIn, j.micBuf);
            for (size_t c = 0; c < p.refIn.size(); ++c) std::swap (p.refIn[c], j.refBuf[c]);
            j.mic = j.micBuf.data();
            for (size_t c = 0; c < p.refIn.size(); ++c) j.refs[c] = j.refBuf[c].data();
            j.out = j.outBuf.data();
        }
        else
        {
            j.mic = p.micIn.data();
            for (size_t c = 0; c < p.refIn.size(); ++c) j.refs[c] = p.refIn[c].data();
            j.out = p.outFifo.data();
        }
    };

    bool haveResult = false;
    if (! smoothActive)
    {
        p.outFromCh0 = linked;
        if (linked)
        {
            // nothing to compute (pending reset commands wait for the next real job)
        }
        else if (p.stale) // only right after switching smoothing off: the core is still busy
            std::fill (p.outFifo.begin(), p.outFifo.begin() + B, 0.0f);
        else
        {
            fillJob (false);
            runJob (j, true);
            haveResult = true;
            if (ch == 0) publishMeters (j);
        }
    }
    else
    {
        // 1. collect the previous hop's result: it plays during the next hop
        if (p.inFlight)
        {
            p.inFlight = false;
            if (waitForJob (j))
            {
                std::swap (p.outFifo, j.outBuf);
                if (ch == 0) publishMeters (j); // before the slot is handed out again
                j.state.store (HopJob::idle, std::memory_order_relaxed);
                haveResult = true;
            }
            else
                p.stale = true; // the worker is late (starved): give this hop up
        }
        p.outFromCh0 = haveResult && j.linked;
        if (! haveResult || j.linked)
            std::fill (p.outFifo.begin(), p.outFifo.begin() + B, 0.0f);

        // 2. hand this hop over
        if (! p.stale)
        {
            fillJob (true);
            if (linked)
                j.state.store (HopJob::done, std::memory_order_relaxed); // nothing to compute
            else
            {
                j.state.store (HopJob::pending, std::memory_order_release);
                if (worker != nullptr) worker->post();
            }
            p.inFlight = true;
        }
    }

    if (ch == 0)
    {
        // fall ~28 dB/s regardless of block size
        const float fall = 28.0f * (float) B / (float) currentSampleRate;
        auto decay = [fall] (std::atomic<float>& m, float& acc)
        {
            const float db = toDb (acc);
            const float prev = m.load();
            m.store (db > prev ? db : juce::jmax (db, prev - fall));
            acc = 0.0f;
        };
        decay (meters.refLevelDb, refPeakAcc);
        decay (meters.micLevelDb, micPeakAcc);
        decay (meters.outLevelDb, outPeakAcc);
    }
}

void AbleAecProcessor::publishMeters (const HopJob& j) noexcept
{
    // channel 0 is representative
    meters.erleDb.store (j.erleDb);
    meters.echoDelayMs.store (j.echoDelayMs + pRefDelay->load());
    meters.leakage.store (j.leakage);
    meters.converged.store (j.converged);
    meters.effFilterMs.store (j.effFilterMs);
    meters.effResAmount.store (j.effRes);
    meters.effResFloorDb.store (j.effFloorDb);
    meters.echoPresent.store (j.echoPresent);
}

juce::AudioProcessorEditor* AbleAecProcessor::createEditor() { return new AbleAecEditor (*this); }

ui::Lang AbleAecProcessor::getUiLanguage() const
{
    const auto v = apvts.state.getProperty ("uiLanguage").toString();
    if (v == "ko") return ui::Lang::ko;
    if (v == "en") return ui::Lang::en;
    return juce::SystemStats::getUserLanguage().startsWithIgnoreCase ("ko")
                   || juce::SystemStats::getDisplayLanguage().startsWithIgnoreCase ("ko")
               ? ui::Lang::ko
               : ui::Lang::en;
}

void AbleAecProcessor::setUiLanguage (ui::Lang l)
{
    apvts.state.setProperty ("uiLanguage", l == ui::Lang::ko ? "ko" : "en", nullptr);
}

void AbleAecProcessor::getStateInformation (juce::MemoryBlock& destData)
{
    auto state = apvts.copyState();
    state.setProperty ("currentPreset", currentPreset.load(), nullptr);
    state.setProperty ("inputRouting", inputRouting.load(), nullptr);
    state.removeChild (state.getChildWithName ("MIDI"), nullptr);
    juce::ValueTree midiMap ("MIDI");
    for (int t = 0; t < ctl::numTargets; ++t)
        midiMap.setProperty ("cc" + juce::String (t), midiCc[(size_t) t].load(), nullptr);
    state.appendChild (midiMap, nullptr);
    if (auto xml = state.createXml())
        copyXmlToBinary (*xml, destData);
}

void AbleAecProcessor::setStateInformation (const void* data, int sizeInBytes)
{
    auto xml = getXmlFromBinary (data, sizeInBytes);
    if (xml == nullptr || ! xml->hasTagName (apvts.state.getType()))
        return;
    auto state = juce::ValueTree::fromXml (*xml);
    if (auto midiMap = state.getChildWithName ("MIDI"); midiMap.isValid())
    {
        for (int t = 0; t < ctl::numTargets; ++t)
            if (midiMap.hasProperty ("cc" + juce::String (t)))
                midiCc[(size_t) t].store ((int) midiMap["cc" + juce::String (t)]);
        state.removeChild (midiMap, nullptr);
    }
    currentPreset.store ((int) state.getProperty ("currentPreset", currentPreset.load()));
    inputRouting.store ((int) state.getProperty ("inputRouting", 0));
    apvts.replaceState (state);
}

//==============================================================================
// presets

juce::File AbleAecProcessor::getUserPresetFolder()
{
   #if JUCE_MAC
    auto base = juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory).getChildFile ("Application Support");
   #else
    auto base = juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory);
   #endif
    return base.getChildFile ("AbleAEC").getChildFile ("Presets");
}

void AbleAecProcessor::reloadUserPresets()
{
    userPresets.clear();
    for (const auto& f : getUserPresetFolder().findChildFiles (juce::File::findFiles, false, "*.xml"))
        if (auto xml = juce::XmlDocument::parse (f); xml != nullptr && xml->hasTagName ("AbleAECPreset"))
            userPresets.add ({ xml->getStringAttribute ("name", f.getFileNameWithoutExtension()), f });
    std::sort (userPresets.begin(), userPresets.end(),
               [] (const UserPreset& a, const UserPreset& b) { return a.name.compareNatural (b.name) < 0; });
}

juce::String AbleAecProcessor::getPresetName (int index, ui::Lang lang) const
{
    const int nf = (int) ctl::factoryPresets().size();
    if (index >= 0 && index < nf)
        return ui::tr (ctl::factoryPresets()[(size_t) index].name, lang);
    if (index >= nf && index < nf + userPresets.size())
        return userPresets[index - nf].name;
    return {};
}

void AbleAecProcessor::applyPreset (int index)
{
    const int nf = (int) ctl::factoryPresets().size();
    if (index < 0 || index >= getNumPresets())
        return;

    // start from the defaults so a preset fully defines the sound
    for (auto* id : ctl::presetParamIds())
        if (auto* p = apvts.getParameter (id))
            p->setValueNotifyingHost (p->getDefaultValue());

    if (index < nf)
    {
        for (const auto& [id, value] : ctl::factoryPresets()[(size_t) index].values)
            setParamReal (id, value);
    }
    else if (auto xml = juce::XmlDocument::parse (userPresets[index - nf].file))
    {
        for (auto* e : xml->getChildWithTagNameIterator ("PARAM"))
            setParamReal (e->getStringAttribute ("id").toRawUTF8(), (float) e->getDoubleAttribute ("value"));
    }
    currentPreset.store (index);
    updateHostDisplay (ChangeDetails().withProgramChanged (true));
}

bool AbleAecProcessor::saveUserPreset (const juce::String& rawName)
{
    const auto name = rawName.trim();
    if (name.isEmpty())
        return false;
    auto folder = getUserPresetFolder();
    if (! folder.createDirectory())
        return false;

    juce::XmlElement xml ("AbleAECPreset");
    xml.setAttribute ("name", name);
    xml.setAttribute ("version", JucePlugin_VersionString);
    for (auto* id : ctl::presetParamIds())
        if (auto* p = dynamic_cast<juce::RangedAudioParameter*> (apvts.getParameter (id)))
        {
            auto* e = xml.createNewChildElement ("PARAM");
            e->setAttribute ("id", id);
            e->setAttribute ("value", p->convertFrom0to1 (p->getValue()));
        }
    const auto file = folder.getChildFile (juce::File::createLegalFileName (name) + ".xml");
    if (! xml.writeTo (file))
        return false;

    reloadUserPresets();
    for (int i = 0; i < userPresets.size(); ++i)
        if (userPresets[i].file == file)
            currentPreset.store ((int) ctl::factoryPresets().size() + i);
    updateHostDisplay (ChangeDetails().withProgramChanged (true));
    return true;
}

bool AbleAecProcessor::deleteUserPreset (int index)
{
    const int nf = (int) ctl::factoryPresets().size();
    if (index < nf || index >= getNumPresets())
        return false;
    const bool ok = userPresets[index - nf].file.deleteFile();
    reloadUserPresets();
    currentPreset.store (0);
    updateHostDisplay (ChangeDetails().withProgramChanged (true));
    return ok;
}

void AbleAecProcessor::setCurrentProgram (int index)
{
    if (juce::MessageManager::existsAndIsCurrentThread())
        applyPreset (index);
    else
    {
        pendingPreset.store (index);
        triggerAsyncUpdate();
    }
}

void AbleAecProcessor::stepPreset (int delta)
{
    const int n = getNumPresets();
    if (n > 0)
        applyPreset (((juce::jmax (0, currentPreset.load()) + delta) % n + n) % n);
}

void AbleAecProcessor::handleAsyncUpdate()
{
    if (const int p = pendingPreset.exchange (-1); p >= 0)
        applyPreset (p);
    if (const int d = pendingPresetStep.exchange (0); d != 0)
        stepPreset (d);
}

//==============================================================================
// parameter actions (shared by MIDI and keyboard shortcuts)

void AbleAecProcessor::setParamReal (const char* id, float value)
{
    if (auto* p = dynamic_cast<juce::RangedAudioParameter*> (apvts.getParameter (id)))
        p->setValueNotifyingHost (p->convertTo0to1 (p->getNormalisableRange().snapToLegalValue (value)));
}

void AbleAecProcessor::nudgeParam (const char* id, float delta)
{
    if (auto* p = dynamic_cast<juce::RangedAudioParameter*> (apvts.getParameter (id)))
        setParamReal (id, p->convertFrom0to1 (p->getValue()) + delta);
}

void AbleAecProcessor::toggleParam (const char* id)
{
    if (auto* p = apvts.getParameter (id))
        p->setValueNotifyingHost (p->getValue() > 0.5f ? 0.0f : 1.0f);
}

void AbleAecProcessor::cycleChoice (const char* id)
{
    if (auto* p = dynamic_cast<juce::AudioParameterChoice*> (apvts.getParameter (id)))
        p->setValueNotifyingHost (p->convertTo0to1 ((float) ((p->getIndex() + 1) % p->choices.size())));
}

//==============================================================================
// MIDI

void AbleAecProcessor::resetMidiMap()
{
    for (int t = 0; t < ctl::numTargets; ++t)
        midiCc[(size_t) t].store (ctl::info ((ctl::Target) t).defaultCc);
    lastCcValue.fill (0);
}

void AbleAecProcessor::handleMidi (const juce::MidiBuffer& midi) noexcept
{
    for (const auto meta : midi)
    {
        const auto msg = meta.getMessage();
        if (msg.isProgramChange())
        {
            pendingPreset.store (msg.getProgramChangeNumber());
            triggerAsyncUpdate();
            continue;
        }
        if (! msg.isController())
            continue;

        const int cc = msg.getControllerNumber();
        const int value = msg.getControllerValue();

        if (const int learn = midiLearn.exchange (-1); learn >= 0)
        {
            for (auto& m : midiCc) // one CC drives one target
                if (m.load() == cc) m.store (-1);
            midiCc[(size_t) learn].store (cc);
            lastCcValue[(size_t) learn] = value;
            continue;
        }

        for (int t = 0; t < ctl::numTargets; ++t)
        {
            if (midiCc[(size_t) t].load() != cc)
                continue;
            const auto& inf = ctl::info ((ctl::Target) t);
            const bool rising = value >= 64 && lastCcValue[(size_t) t] < 64;
            lastCcValue[(size_t) t] = value;
            auto* param = inf.paramId != nullptr ? apvts.getParameter (inf.paramId) : nullptr;

            switch (inf.kind)
            {
                case ctl::Kind::continuous:
                    if (param != nullptr) param->setValueNotifyingHost ((float) value / 127.0f);
                    break;
                case ctl::Kind::toggle:
                    if (param != nullptr) param->setValueNotifyingHost (value >= 64 ? 1.0f : 0.0f);
                    break;
                case ctl::Kind::choice:
                    if (auto* choice = dynamic_cast<juce::AudioParameterChoice*> (param))
                    {
                        const int n = choice->choices.size();
                        choice->setValueNotifyingHost (choice->convertTo0to1 ((float) juce::jmin (n - 1, value * n / 128)));
                    }
                    break;
                case ctl::Kind::trigger:
                    if (! rising) break;
                    if ((ctl::Target) t == ctl::Target::reset) requestReset();
                    else
                    {
                        pendingPresetStep.fetch_add ((ctl::Target) t == ctl::Target::presetNext ? 1 : -1);
                        triggerAsyncUpdate();
                    }
                    break;
            }
        }
    }
}

//==============================================================================
// app input routing

void AbleAecProcessor::setInputRouting (InputRouting r)
{
    inputRouting.store ((int) r);
}

void AbleAecProcessor::applyInputRouting (juce::AudioBuffer<float>& buffer) noexcept
{
    // "1 mic, 2 speaker": device input 1 is the mic (to both main channels), input 2 the reference
    if (getInputRouting() != InputRouting::mic1Ref2 || buffer.getNumChannels() < 4)
        return;
    const int n = buffer.getNumSamples();
    buffer.copyFrom (2, 0, buffer, 1, 0, n);
    buffer.copyFrom (3, 0, buffer, 1, 0, n);
    buffer.copyFrom (1, 0, buffer, 0, 0, n);
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new AbleAecProcessor(); }
