#include <jack/jack.h>
#include <jack/thread.h>
#include <sndfile.h>
#include <cmath>
#include <cstring>
#include <algorithm>
#include <unistd.h>
#include <sys/mman.h>
#include <sched.h>
#include <pthread.h>
#include <semaphore.h>
#include <time.h>
#include <cerrno>
#include <thread>
#include <iostream>
#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif
#include <fftw3.h>
#include <complex>
#include "audio_engine.hpp"

struct AudioEngine::JackState {
        jack_client_t* client = nullptr;
        jack_port_t* outL = nullptr;
        jack_port_t* outR = nullptr;
        jack_port_t* in = nullptr;
        AudioEngine* engine = nullptr;
    };
FILE* out = nullptr;
Event* currentEv;

// ======================================================
// =============== AUDIO ENGINE CONSTRUCTOR =============
// ======================================================

std::vector<std::vector<Clip>> g_clips(MAX_TRACKS);
std::mutex g_clipsMutex;
std::vector<std::vector<AutoLane>> g_automation(MAX_TRACKS);
std::mutex g_automationMutex;
AutoLane g_globalLanes[GLOBAL_LANES];

AudioEngine::AudioEngine() {
    // Lock memory to avoid page faults in audio thread
    mlockall(MCL_CURRENT | MCL_FUTURE);
    for (auto& g : trackGain) g = 1.0f;
    mixGain.fill(1.0f);
    laneGain.fill(-1.0f);
    for (auto& a : trackAudible) a = true;
    for (auto& m : trackMonitor) m = false;
    recRing.assign(REC_RING, 0.0f);
    busData.assign((size_t)MAX_TRACKS * 2 * MAX_BLOCK, 0.0f);
    clipInData.assign((size_t)MAX_TRACKS * MAX_BLOCK, 0.0f);
    metroBuf.assign(MAX_BLOCK, 0.0f);
    fxScratch.assign((size_t)MAX_TRACKS * 2 * MAX_BLOCK, 0.0f);
}

AudioEngine::~AudioEngine() {
    stop();          // JACK's workers, after its callbacks have stopped
    stopWorkers();   // offline ones
    munlockall();
}

bool freeze = false;
float phaseF[10] = { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };
//std::complex<__float128> left = -0.7419066419869599251f + 0.1260499811608772194i;
//std::complex<__float128> right = -0.741906641986960028347337263f + 0.126049981160877173433591185i;

// ======================================================
// ================== JACK CALLBACK ======================
// ======================================================

int jackProcess(jack_nframes_t nframes, void* arg)
{
    AudioEngine::JackState* js = static_cast<AudioEngine::JackState*>(arg);
    AudioEngine* engine = js->engine;

    float* outL = (float*)jack_port_get_buffer(js->outL, nframes);
    float* outR = (float*)jack_port_get_buffer(js->outR, nframes);

    // An offline export is running processAudio() itself: stay silent
    std::unique_lock<std::mutex> processLock(engine->processMutex, std::try_to_lock);
    if (!processLock.owns_lock()) {
        memset(outL, 0, nframes * sizeof(float));
        memset(outR, 0, nframes * sizeof(float));
        return 0;
    }
    const float* input = js->in ? (const float*)jack_port_get_buffer(js->in, nframes) : nullptr;
    if (engine->tunerEnabled && input) {
      const float* in = input;
      memcpy(audioIn + audioi, in, sizeof(float) * (audioi + nframes <= audioBufferSize ? nframes : audioBufferSize - audioi));
      if (audioi + nframes >= audioBufferSize) {
        newAudioIn = true;
        audioi = 0;
      } else {
        audioi += nframes;
        if (audioi > audioBufferSize)
          audioi = audioBufferSize;
      }
    }

    /*printf("i: %d\n", audioOuti);
    if (newAudioOut && audioOuti == audioBufferSize) {
      printf("reset\n");
      memcpy(audioOut, pendingAudioOut, audioBufferSize);
      audioOuti = 0;
      newAudioOut = false;
    }

    if (audioOuti != audioBufferSize) {
      int len = (audioOuti + nframes > audioBufferSize) ? audioBufferSize - audioOuti : nframes;
      memcpy(outL, audioOut + audioOuti, len);
      memcpy(outR, audioOut + audioOuti, len);
      //printf("audioOuti: %d, nframes: %d, len: %d, outL: %f, audioOut:%f\n", audioOuti, nframes, len, outL[0], audioOut[audioOuti]);
      audioOuti += len;
      if (audioOuti > audioBufferSize) {
        audioOuti = audioBufferSize;
      }
    } else {
      printf("none\n");
    }*/

    engine->noteAudioPriority();
    engine->processAudio(outL, outR, input, nframes);

    return 0;
}

// ======================================================
// ======================= START =========================
// ======================================================

bool AudioEngine::start() {
    if (jack) return true;

    jack = new JackState;
    jack->engine = this;

    OSCSettings startingProfile = {WaveformType::Sine, 0.2f, 0.2f, 0.7f, 0.025f, 0.16f};
    for (int i = 0; i < MAX_TRACKS; i++) {
        profiles[i].settings[0] = startingProfile;
        profiles[i].settings[1] = startingProfile;
        profiles[i].settings[2] = startingProfile;
        profiles[i].settings[1].gain = 0.0f;
        profiles[i].settings[2].gain = 0.0f;
        profiles[i].settings[0].freq = 0.0f;
        profiles[i].settings[1].freq = 0.0f;
        profiles[i].settings[2].freq = 0.0f;
    }

    const char* clientName = "AudioEngine";
    jack_status_t status;

    jack->client = jack_client_open(clientName, JackNullOption, &status);
    if (!jack->client) {
        std::cerr << "Failed to open JACK client\n";
        delete jack;
        jack = nullptr;
        return false;
    }

    sampleRate = jack_get_sample_rate(jack->client);

    if (!pd.init((int)sampleRate))
        std::cerr << "libpd failed to initialise; Pd patches won't play\n";

    jack->outL = jack_port_register(
        jack->client, "out_L",
        JACK_DEFAULT_AUDIO_TYPE,
        JackPortIsOutput, 0);

    jack->outR = jack_port_register(
        jack->client, "out_R",
        JACK_DEFAULT_AUDIO_TYPE,
        JackPortIsOutput, 0);

    jack->in = jack_port_register(
        jack->client, "in_L",
        JACK_DEFAULT_AUDIO_TYPE,
        JackPortIsInput, 0);

    if (!jack->outL || !jack->outR) {
        std::cerr << "Failed to register JACK ports\n";
        stop();
        return false;
    }

    // Set JACK callback
    jack_set_process_callback(jack->client, jackProcess, jack);

    if (jack_activate(jack->client) != 0) {
        std::cerr << "Failed to activate JACK client\n";
        stop();
        return false;
    }

    startWorkers();

    const char** ports;

    // Connect L
    ports = jack_get_ports(jack->client, nullptr, nullptr,
                        JackPortIsInput | JackPortIsPhysical);
    if (ports && ports[0]) {
        jack_connect(jack->client, 
            jack_port_name(jack->outL),
            ports[0]);
    }

    // Connect R
    if (ports && ports[1]) {
        jack_connect(jack->client, 
            jack_port_name(jack->outR),
            ports[1]);
    }

    // Free the list
    if (ports) free(ports);

    // Record from the first physical capture port
    ports = jack_get_ports(jack->client, nullptr, JACK_DEFAULT_AUDIO_TYPE,
                           JackPortIsOutput | JackPortIsPhysical);
    if (jack->in && ports && ports[0])
        jack_connect(jack->client, ports[0], jack_port_name(jack->in));
    if (ports) free(ports);

    return true;
}


// ======================================================
// ======================= LATENCY =======================
// ======================================================

uint32_t AudioEngine::bufferSize() const {
    return jack && jack->client ? jack_get_buffer_size(jack->client) : 0;
}

bool AudioEngine::setBufferSize(uint32_t frames) {
    if (!jack || !jack->client || frames == 0) return false;
    // PipeWire applies it a cycle or two later, so bufferSize() can still
    // give the old size straight after this returns.
    return jack_set_buffer_size(jack->client, frames) == 0;
}

uint32_t AudioEngine::roundTripLatency() const {
    if (!jack || !jack->client) return 0;
    jack_latency_range_t out{}, in{};
    jack_port_get_latency_range(jack->outL, JackPlaybackLatency, &out);
    if (jack->in) jack_port_get_latency_range(jack->in, JackCaptureLatency, &in);
    return out.max + in.max;
}

// ======================================================
// ======================== STOP =========================
// ======================================================

void AudioEngine::stop() {
    if (!jack) return;

    if (jack->client) {
        // No more callbacks first: the audio thread waits on the workers, so
        // they can't go while it might be running. They were made through
        // the client, so they go before it closes.
        jack_deactivate(jack->client);
        stopWorkers();
        jack_client_close(jack->client);
    }

    delete jack;
    jack = nullptr;
}


// ======================================================
// ============= MESSAGE SENDING METHODS ================
// ======================================================

void AudioEngine::setFrequency(float hz) {
    Message m;
    m.type = MessageType::SetFrequency;
    m.fValue = hz;
    messageQueue.push(m);
}

void AudioEngine::setJump(float j) {
  Message m;
  m.type = MessageType::JumpSize;
  m.fValue = j;
  messageQueue.push(m);
}

void AudioEngine::setGain(float g) {
    Message m;
    m.type = MessageType::SetGain;
    m.fValue = g;
    messageQueue.push(m);
}

void AudioEngine::setPlayState(bool on) {
  if (!out)
    out = fopen("out.csv", "w+");
  else
    out = nullptr;
  printf("play\n");
  Message m;
  m.type = MessageType::SetPlayState;
  m.bValue = on;
  messageQueue.push(m);
}

void AudioEngine::setWaveform(WaveformType w) {
    Message m;
    m.type = MessageType::SetWaveform;
    m.waveform = w;
    messageQueue.push(m);
}

void AudioEngine::setTempoMap(const TempoMap& map) {
    std::lock_guard<std::mutex> lock(tempoMutex);
    tempoPending = map;
    tempoDirty.store(true, std::memory_order_release);
}

// Audio thread. Whatever is playing keeps its place in the music: the sample
// counter, and everything timed by it, moves to where that place now falls.
void AudioEngine::adoptTempoMap() {
    if (!tempoDirty.load(std::memory_order_acquire)) return;
    std::unique_lock<std::mutex> lock(tempoMutex, std::try_to_lock);
    if (!lock.owns_lock()) return;
    std::swap(tempoMap, tempoPending);
    tempoDirty.store(false, std::memory_order_relaxed);
    lock.unlock();

    updateLoopSamples();
    if (!isPlaying) return;
    const int64_t moved = (int64_t)std::llround(sampleAtBeat(currentBeat)) - (int64_t)sampleCounter;
    sampleCounter = (uint64_t)((int64_t)sampleCounter + moved);
    for (auto& v : clipVoices)
        if (v.active) v.startSc += moved;
    for (PercOff& o : percOffs)
        if (o.active) o.due = (uint64_t)((int64_t)o.due + moved);
}

void AudioEngine::updateLoopSamples() {
    loopStartSamples = (uint64_t)std::floor(sampleAtBeat(loopStartBeat));
    loopEndSamples = loopEndBeat > loopStartBeat ? (uint64_t)std::floor(sampleAtBeat(loopEndBeat)) : 0;
}

void AudioEngine::setADSR(const ADSRParams& a) {
    Message m;
    m.type = MessageType::SetADSR;
    m.adsr = a;
    messageQueue.push(m);
}

void AudioEngine::setProfile(const Profile& p, int n) {
  if (n >= 0 && n < MAX_TRACKS)
    profiles[n] = p;
}

Profile AudioEngine::getProfile(int n) {
  return (n >= 0 && n < MAX_TRACKS) ? profiles[n] : Profile{};
}

void AudioEngine::setTrackGain(int track, float db) {
    if (track >= 0 && track < MAX_TRACKS) trackGain[track] = PdHost::dbToGain(db);
}

void AudioEngine::setTrackAudible(int track, bool on) {
    if (track >= 0 && track < MAX_TRACKS) trackAudible[track] = on;
}

void AudioEngine::setTrackMonitor(int track, bool on) {
    if (track >= 0 && track < MAX_TRACKS) trackMonitor[track] = on;
}

size_t AudioEngine::drainRecording(std::vector<float>& out) {
    size_t r = recRead.load(std::memory_order_relaxed);
    size_t w = recWrite.load(std::memory_order_acquire);
    size_t n = 0;
    for (; r != w; r = (r + 1) % REC_RING, n++) out.push_back(recRing[r]);
    recRead.store(r, std::memory_order_release);
    return n;
}

void AudioEngine::startClip(int track, uint32_t clip, double beat) {
    for (auto& v : clipVoices) {
        if (v.active) continue;
        v = {true, track, clip, (int64_t)std::llround(sampleAtBeat(beat))};
        return;
    }
}

void AudioEngine::stopClip(int track, uint32_t clip) {
    for (auto& v : clipVoices)
        if (v.active && v.track == track && v.clip == clip) v.active = false;
}

void AudioEngine::stopAllClips() {
    for (auto& v : clipVoices) v.active = false;
}

void AudioEngine::toggleFreeze() {
    freeze = !freeze;
}

void AudioEngine::setEvents(EventTree* newEvents) {
    b = 0.0f;
    Message m;
    m.type = MessageType::ReplaceEvents;
    m.events = newEvents;
    messageQueue.push(m);
}

void AudioEngine::resetSampleCounter(double beat, double loopStart, double loopEnd) {
    playBeat.store(beat, std::memory_order_relaxed);   // until the next block reports
    Message m;
    m.type = MessageType::ResetSampleCounter;
    m.position = beat;
    m.loopStart = loopStart;
    m.loopEnd = loopEnd;
    messageQueue.push(m);
}

void AudioEngine::setLoop(double loopStart, double loopEnd) {
    Message m;
    m.type = MessageType::SetLoop;
    m.loopStart = loopStart;
    m.loopEnd = loopEnd;
    messageQueue.push(m);
}

void AudioEngine::toggleTuner() {
  tunerEnabled = !tunerEnabled;
}



// ======================================================
// =============== APPLY MESSAGES (RT-SAFE) ==============
// ======================================================

void AudioEngine::applyMessages() {
    Message msg;
    adoptTempoMap();
    while (messageQueue.pop(msg)) {
        switch (msg.type) {

        case MessageType::SetGain:
            gain = msg.fValue;
            break;

        case MessageType::SetPlayState:
            isPlaying = msg.bValue;
            pd.setPlaying(isPlaying);
            if (!isPlaying) {
                pd.allNotesOff(); instrumentsAllNotesOff(0); stopAllClips();
                for (auto& o : percOffs) o.active = false;
            }
            autoEpoch++;
            break;

        case MessageType::SetFrequency:
            ref = msg.fValue;
            pd.setRefFreq(ref);
            for (int i = 0; i < 10; i++)
              phaseF[i] = 0.0f;
            break;

        case MessageType::JumpSize:
            power = msg.fValue;
            for (int i = 0; i < 10; i++)
              phaseF[i] = 0.0f;
            break;

        case MessageType::SetWaveform:
            waveform = msg.waveform;
            break;

        case MessageType::SetADSR:
            adsr = msg.adsr;
            break;

        case MessageType::Freeze:
            freeze = true;
            break;

        case MessageType::ResetSampleCounter:
            pd.allNotesOff();
            instrumentsAllNotesOff(0);
            stopAllClips();
            for (auto& o : percOffs) o.active = false;
            autoEpoch++;
            currentBeat = std::max(0.0, msg.position);
            sampleCounter = (uint64_t)std::floor(sampleAtBeat(currentBeat));
            loopStartBeat = msg.loopStart;
            loopEndBeat = msg.loopEnd;
            updateLoopSamples();
            nextEventIndex = 0;
            metroBeat = INT64_MIN;   // click again if restarting on a beat
            catchingUp = true;
            // Clear voices
            for (size_t i = 0; i < MAX_VOICES; ++i) {
                for (int j = 0; j < 3; j++) {
                    voiceStates[i][j] = 0;
                    voiceEnvs[i][j] = 0.0f;
                    voicePhases[i][j] = 0.0f;
                    voiceFreqs[i][j] = 0.0f;
                }
                voiceProfiles[i] = 0;
            }
            divisorSmooth = 1.0f;
            break;

        case MessageType::SetLoop:
            loopStartBeat = msg.loopStart;
            loopEndBeat = msg.loopEnd;
            updateLoopSamples();
            break;

        case MessageType::ReplaceEvents:
            stagingEvents = *msg.events;
            hasPendingEventSwap = true;
            break;
        }
    }

    // Swap event list outside message loop
    if (hasPendingEventSwap) {
        activeEvents = stagingEvents;
        currentEv = activeEvents.root;
        while (currentEv && currentEv->left) {
          currentEv = currentEv->left;
        }
        hasPendingEventSwap = false;
        catchingUp = true;

        nextEventIndex = 0;
    }
}

float toPrint[100];
int printIndex = 0;
int countdown = 52;

// ======================================================
// ================= WAVEFORM GENERATION =================
// ======================================================

inline float generateSample(WaveformType wf, float phase) {
    switch (wf) {
    case WaveformType::Sine:
        return sinf(2.0f * M_PI * phase);

    case WaveformType::Square:
        return (phase < 0.5f ? 1.0f : -1.0f);

    case WaveformType::Saw:
        return 2.0f * (phase - 0.5f);

    case WaveformType::Triangle:
        return 2.0f * fabsf(2.0f * (phase - 0.5f)) - 1.0f;

    case WaveformType::Noise:
        return ((float)rand() / RAND_MAX) * 2.0f - 1.0f;
    }
    return 0.0f;
}



// ======================================================
// ======================= ADSR ==========================
// ======================================================

// float AudioEngine::updateADSR(float dt)
// {
//     ADSRParams& p = adsr;

//     if (noteOn) {
//         if (envelope < 1.0f) {
//             envelope += dt / p.attack;
//             if (envelope >= 1.0f) envelope = 1.0f;
//         }
//         else if (envelope > p.sustain) {
//             envelope -= dt / p.decay;
//             if (envelope <= p.sustain) envelope = p.sustain;
//         }
//     }
//     else {
//         envelope -= dt / p.release;
//         if (envelope < 0.0f) envelope = 0.0f;
//     }

//     return envelope;
// }

// ======================================================
// ==================== PROCESS AUDIO ====================
// ======================================================

/*void AudioEngine::processAudio(float* outL, float* outR, uint32_t frames) {
    // Zero buffers
    memset(outL, 0, frames * sizeof(float));
    memset(outR, 0, frames * sizeof(float));

    applyMessages();

    if (!isPlaying) {
        sampleCounter += frames;
        return;
    }

    const float sr = sampleRate;
    //ref += 0.01;

    const double secondsPerBeat = 60.0 / tempoBPM;
    const double samplesPerBeat = secondsPerBeat * sampleRate;
    for (uint32_t in = 0; in < frames; ++in)
    {
        float s = 0.0f;

        // Phase & sample
        float freq = ref;
        int i = 0;
        int iters = std::floor((std::log(20000) / std::log(freq)) / power);
        while (freq < 20000) {

          float phase = phaseF[i];

          phase += freq / sr;
          if (phase >= 1.0f) phase -= 1.0f;
          phaseF[i] = phase;
          float voiceSample = generateSample(WaveformType::Sine, phase);

          s += voiceSample / 20;
          freq = std::pow(freq, power);
          i++;
        }
        if (s > 1.0f) {
          s = 1.0f;
        }
        if (s < -1.0f) {
          s = -1.0f;
        }
        outL[in] = s;
        outR[in] = s;
        sampleCounter++;
    }
}*/

// Next event the sequencer acts on: note starts/ends, perc blips, clip starts/ends.
static Event* next_playable(Event* ev) {
    if (ev) ev = next(ev);
    while (ev && ev->type != EV_NOTE_START && ev->type != EV_NOTE_END && ev->type != EV_PERC &&
           ev->type != EV_AUDIO_START && ev->type != EV_AUDIO_END)
        ev = next(ev);
    return ev;
}

// One sample of the metronome at sample index `sc`: a short sine blip that
// starts whenever the playhead reaches a whole beat.
float AudioEngine::metronomeSample(uint64_t sc) {
    int64_t beat = (int64_t)std::floor(beatAtSample(sc));
    if (beat != metroBeat) {
        // Only click on the beat itself, not when starting (or looping) mid-beat
        bool onBeat = (double)sc - sampleAtBeat((double)beat) < 1.0;
        if (onBeat && metronome.load(std::memory_order_relaxed) && !exporting) {
            metroFreq = (beat % 4 == 0) ? 1760.0f : 1320.0f;
            metroPhase = 0.0f;
            metroEnv = 0.35f;
        }
        metroBeat = beat;
    }
    if (metroEnv < 1e-4f) return 0.0f;
    float s = metroEnv * sinf(2.0f * (float)M_PI * metroPhase);
    metroPhase += metroFreq / sampleRate;
    if (metroPhase >= 1.0f) metroPhase -= 1.0f;
    metroEnv *= std::exp(-1.0f / (0.015f * sampleRate));   // ~15 ms decay
    return s;
}

// Fires every event the playhead (currentBeat) has reached. `offset` is
// where in the current block that is, for the VST3 plugins.
void AudioEngine::fireDueEvents(uint32_t blockFrames, uint32_t offset) {
    if (catchingUp) catchUp(blockFrames, offset);
    while (currentEv && currentEv->beat <= currentBeat) {
        playEvent(currentEv, blockFrames, offset);
        pd.diag.events++;
        currentEv = next_playable(currentEv);
    }
}

// Playback starting at currentBeat, with currentEv anywhere before it.
// Firing every earlier event at once used to send hundreds of note-ons and
// -offs in one block, more than a VST3 instrument's event list holds (512):
// the rest, including the notes at the playhead and some note-offs, were
// lost, so notes went missing or hung. Now only what is still sounding is
// started. Events within a hair of the playhead still play normally, as
// the playhead's beat goes through float seconds and back.
void AudioEngine::catchUp(uint32_t blockFrames, uint32_t offset) {
    catchingUp = false;
    const double before = currentBeat - 1e-4;
    size_t open = 0;
    for (; currentEv && currentEv->beat < before; currentEv = next_playable(currentEv)) {
        Event* e = currentEv;
        if (e->type == EV_NOTE_START || e->type == EV_AUDIO_START) {
            if (open < sounding.size()) sounding[open++] = e;
        } else if (e->type == EV_NOTE_END || e->type == EV_AUDIO_END) {
            // A note's end can carry another track than its start (moving a
            // note between tracks only changes the start), and note ids are
            // unique, so notes match by id. Clip ids are per track.
            const bool note = e->type == EV_NOTE_END;
            for (size_t k = 0; k < open; k++) {
                const Event* s = sounding[k];
                if (s->id != e->id || s->type != (note ? EV_NOTE_START : EV_AUDIO_START) ||
                    (!note && s->profile != e->profile)) continue;
                std::copy(sounding.begin() + k + 1, sounding.begin() + open, sounding.begin() + k);
                open--;
                break;
            }
        }
        // Perc hits before the playhead are over: skipped
    }
    for (size_t k = 0; k < open; k++) {
        playEvent(sounding[k], blockFrames, offset);
        pd.diag.events++;
    }
}

void AudioEngine::playEvent(Event* ev, uint32_t blockFrames, uint32_t offset) {
    if (ev->type == EV_NOTE_START) {
        int t = ev->profile;
        float freq = ref * ev->ratio.eval();
        float noteGain = PdHost::dbToGain(ev->gainDb);
        bool played = false;
        if (pd.routes(t)) {
            pd.noteOn(t, ev->id, freq, 1.0f, noteGain);
            played = true;
        }
        if (t >= 0 && t < MAX_TRACKS && plugins[t].instrument) {
            // The note's gain becomes its velocity: 0 dB = 100/127
            float velocity = std::clamp(noteGain * (100.0f / 127.0f), 0.0f, 1.0f);
            plugins[t].instrument->noteOn((int)offset, ev->id, freq, velocity);
            played = true;
        }
        if (!played) pd.diag.unroutedNotes++;   // track has no patch or instrument
    } else if (ev->type == EV_NOTE_END) {
        pd.noteOff(ev->id);
        for (TrackPlugins& tp : plugins)
            if (tp.instrument) tp.instrument->noteOff((int)offset, ev->id);
    } else if (ev->type == EV_PERC) {
        // Starting (or looping back) mid-song skips past every
        // earlier event at once; only play hits that are due now.
        double lateSamples = (double)sampleCounter - sampleAtBeat(ev->beat);
        if (lateSamples <= blockFrames) {
            // The blip's velocity is kept as a gain, like a note's (0 dB = 1)
            float g = PdHost::dbToGain(ev->gainDb);
            pd.hit(ev->profile, g);
            percNoteOn(ev->profile, ev->id, g, offset);
        }
    } else if (ev->type == EV_AUDIO_START) {
        // Started late (mid-clip) it still plays from the right place
        startClip(ev->profile, ev->id, ev->beat);
    } else if (ev->type == EV_AUDIO_END) {
        stopClip(ev->profile, ev->id);
    }
}

// Sequencer + mixer. Each track renders into its own bus (its Pd patch, or
// its clips when it has no patch); the buses are then summed with the
// metronome into the output. Works in pieces of at most MAX_BLOCK frames.
void AudioEngine::processAudio(float* outL, float* outR, const float* input, uint32_t frames)
{
    // Take libpd for this block. If the main thread is busy with it, Pd is
    // silent for this block and note messages are queued, not lost.
    pd.beginBlock();
    applyMessages();
    pd.setTempo((float)tempoMap.bpmAt(currentBeat));
    pd.sendParams();   // gains and song parameters that changed (tempo, play state, ...)

    pd.diag.playing = isPlaying;
    pd.diag.frozen = freeze;
    pd.diag.nextBeat = currentEv ? currentEv->beat : -1.0f;

    // Recording starts with the first block of playback after it's requested
    if (recRequested && isPlaying && !recActive) {
        recStartBeat = beatAtSample(sampleCounter);
        recCaptured = 0;
        recPassCount = 0;
        recActive = true;
    } else if (recActive && (!recRequested || !isPlaying)) {
        recActive = false;
    }

    // Clip lists are only read while the main thread isn't changing them
    std::unique_lock<std::mutex> clipLock(g_clipsMutex, std::try_to_lock);

    for (uint32_t done = 0; done < frames;) {
        uint32_t n = std::min<uint32_t>(MAX_BLOCK, frames - done);
        processBlock(outL + done, outR + done, input ? input + done : nullptr, n,
                     clipLock.owns_lock());
        done += n;
    }

    pd.diag.beat = (float)currentBeat;
    playBeat.store(currentBeat, std::memory_order_relaxed);
    pd.endBlock();
}

// One piece of at most MAX_BLOCK frames. While playing it's cut into
// segments that end where the next event falls due or the loop wraps, so
// events fire on the right sample and everything within a segment can be
// rendered as a block.
void AudioEngine::processBlock(float* outL, float* outR, const float* input, uint32_t n,
                               bool clipsReadable)
{
    for (int t = 0; t < MAX_TRACKS; t++) {
        std::fill_n(busL(t), n, 0.0f);
        std::fill_n(busR(t), n, 0.0f);
    }
    std::fill_n(metroBuf.data(), n, 0.0f);
    const uint64_t blockStart = sampleCounter;   // for the plugins' transport

    for (uint32_t pos = 0; pos < n;) {
        uint32_t len = n - pos;
        if (isPlaying) {
            currentBeat = beatAtSample(sampleCounter);
            b = currentBeat;
            if (!freeze) {
                fireDueEvents(n, pos);
                // End the segment where the next event falls due (at least one
                // frame, in case rounding leaves it just short)
                if (currentEv) {
                    double due = std::ceil(sampleAtBeat(currentEv->beat)) - (double)sampleCounter;
                    if (due < len) len = (uint32_t)std::max(1.0, due);
                }
            }
            // ...or where the counter passes the loop end
            if (loopEndSamples > 0) {
                int64_t toWrap = (int64_t)loopEndSamples + 1 - (int64_t)sampleCounter;
                if (toWrap < 1) len = 1;
                else if (toWrap < (int64_t)len) len = (uint32_t)toWrap;
            }
            // ...or where a perc hit on a VST3 instrument ends
            len = firePercOffs(pos, len);
            if (!freeze) applyAutomation(pos, len);
        }

        renderSegment(pos, len, input, clipsReadable);
        pos += len;
        if (!isPlaying) continue;

        if (!freeze) sampleCounter += len;

        // Loop: jump back, release everything, restart the event list
        if (loopEndSamples > 0 && sampleCounter > loopEndSamples) {
            sampleCounter = loopStartSamples;
            metroBeat = INT64_MIN;
            pd.allNotesOff();
            instrumentsAllNotesOff((int)std::min(pos, n - 1));
            stopAllClips();
            for (auto& o : percOffs) o.active = false;
            autoEpoch++;
            // While recording, each pass round the loop becomes its own take
            int k = recPassCount;
            if (recActive && k < (int)recPassEnds.size()) {
                recPassEnds[k] = recCaptured;
                recPassCount = k + 1;
            }
            currentEv = activeEvents.get_first();
            catchingUp = true;
        }
    }

    // VST3 instruments add to their track's bus, then its effects process it
    processPlugins(n, blockStart);

    // Mix: every audible track's bus, through its gain (a post-FX fader, so
    // it works whatever makes the sound: clips, Pd or a VST3 instrument),
    // plus the metronome. Muted tracks are still rendered (so Pd and VST3
    // tails carry on), just not heard. Gain changes ramp over the block so
    // moving the slider doesn't click.
    // The master gain lane scales the tracks but not the metronome, which
    // should stay audible through a fade.
    float masterTarget = masterGain;
    {
        std::unique_lock<std::mutex> lock(g_automationMutex, std::try_to_lock);
        if (lock.owns_lock()) {
            // Where the block ends, so the ramp below arrives on time
            const double beat = isPlaying ? beatAtSample(sampleCounter) : currentBeat;
            const AutoLane& lane = g_globalLanes[GLOBAL_GAIN];
            masterTarget = lane.points.empty() ? 1.0f : masterGainFromValue(lane.valueAt(beat));
            // Track gain lanes. One being recorded (held) leaves the fader in
            // charge, which is what's moving it.
            for (int t = 0; t < MAX_TRACKS; t++) {
                laneGain[t] = -1.0f;
                if (t >= (int)g_automation.size()) continue;
                for (const AutoLane& l : g_automation[t])
                    if (l.plugin == AUTO_TRACK_GAIN && !l.points.empty() && !l.held)
                        laneGain[t] = PdHost::dbToGain(trackDbFromValue(l.valueAt(beat)));
            }
        }
        // Without the lock, the lanes' last values stand for this block
    }
    const float master0 = masterGain;
    const float masterStep = n > 0 ? (masterTarget - master0) / (float)n : 0.0f;
    masterGain = masterTarget;

    std::array<bool, MAX_TRACKS> audible;
    std::array<float, MAX_TRACKS> g0, gStep;
    for (int t = 0; t < MAX_TRACKS; t++) {
        audible[t] = trackAudible[t].load(std::memory_order_relaxed);
        float target = laneGain[t] >= 0.0f ? laneGain[t] : trackGain[t].load(std::memory_order_relaxed);
        g0[t] = mixGain[t];
        gStep[t] = n > 0 ? (target - g0[t]) / (float)n : 0.0f;
        mixGain[t] = target;
    }
    for (uint32_t i = 0; i < n; i++) {
        float l = 0.0f, r = 0.0f;
        for (int t = 0; t < MAX_TRACKS; t++) {
            if (!audible[t]) continue;
            const float g = g0[t] + gStep[t] * (float)(i + 1);
            l += busL(t)[i] * g;
            r += busR(t)[i] * g;
        }
        const float master = master0 + masterStep * (float)(i + 1);
        outL[i] = std::clamp(metroBuf[i] + l * master, -1.0f, 1.0f);
        outR[i] = std::clamp(metroBuf[i] + r * master, -1.0f, 1.0f);
    }

    if (!isPlaying) sampleCounter += n;
}

// Renders frames [pos, pos + len) of the current block into the track buses.
// No events fall due inside the segment, so sample i of it is at
// sampleCounter + i (or stays at sampleCounter while frozen).
void AudioEngine::renderSegment(uint32_t pos, uint32_t len, const float* input,
                                bool clipsReadable)
{
    const uint64_t sc = sampleCounter;
    const uint32_t step = freeze ? 0 : 1;

    // Clips, positioned by the sample counter so they stay in time. A track
    // with a Pd patch plays them through it ([tabreceive~ $0-in]); otherwise
    // they go straight onto its bus.
    std::array<bool, MAX_TRACKS> hasClipIn{};
    if (isPlaying && clipsReadable) {
        for (const ClipVoice& v : clipVoices) {
            if (!v.active || v.track < 0 || v.track >= MAX_TRACKS || v.track >= (int)g_clips.size()) continue;
            const auto& clips = g_clips[v.track];
            if (v.clip >= clips.size()) continue;
            const Clip& c = clips[v.clip];
            const bool toPd = pd.routes(v.track);
            float* dst = toPd ? clipIn(v.track) : busL(v.track) + pos;
            if (toPd && !hasClipIn[v.track]) {
                std::fill_n(dst, len, 0.0f);
                hasClipIn[v.track] = true;
            }
            int64_t first = (int64_t)sc - v.startSc + (int64_t)c.startSample;
            for (uint32_t i = 0; i < len; i++) {
                int64_t p = first + (int64_t)(i * step);
                if (p < 0 || p >= (int64_t)c.samples.size()) continue;
                dst[i] += c.samples[(size_t)p];   // track gain is applied in the mix
            }
            if (!toPd)   // mono clip: same on both sides
                for (uint32_t i = 0; i < len; i++) busR(v.track)[pos + i] = busL(v.track)[pos + i];
        }
    }

    // Monitored tracks get the live input, playing or not: into the Pd
    // patch's input like clip audio, or onto the bus (both sides, it's mono),
    // where the track's effects then process it
    if (input) {
        for (int t = 0; t < MAX_TRACKS; t++) {
            if (!trackMonitor[t].load(std::memory_order_relaxed)) continue;
            if (pd.routes(t)) {
                float* dst = clipIn(t);
                if (!hasClipIn[t]) {
                    std::fill_n(dst, len, 0.0f);
                    hasClipIn[t] = true;
                }
                for (uint32_t i = 0; i < len; i++) dst[i] += input[pos + i];
            } else {
                for (uint32_t i = 0; i < len; i++) {
                    busL(t)[pos + i] += input[pos + i];
                    busR(t)[pos + i] += input[pos + i];
                }
            }
        }
    }

    // Pd runs for every track with a patch, playing or not, so release tails
    // finish and patches being edited stay audible.
    for (int t = 0; t < MAX_TRACKS; t++)
        if (pd.routes(t))
            pd.render(t, hasClipIn[t] ? clipIn(t) : nullptr, busL(t) + pos, busR(t) + pos, (int)len);

    if (!isPlaying) return;

    for (uint32_t i = 0; i < len; i++) {
        metroBuf[pos + i] = metronomeSample(sc + i * step);

        // Capture the input while recording
        if (recActive && input) {
            size_t w = recWrite.load(std::memory_order_relaxed);
            size_t next = (w + 1) % REC_RING;
            // Dropped only if the main thread stalls for the whole ring (~40 s)
            if (next != recRead.load(std::memory_order_acquire)) {
                recRing[w] = input[pos + i];
                recWrite.store(next, std::memory_order_release);
                recCaptured++;
            }
        }
    }
}




void AudioEngine::instrumentsAllNotesOff(int offset) {
    for (TrackPlugins& tp : plugins)
        if (tp.instrument) tp.instrument->allNotesOff(offset);
}

// A perc blip on a track with a VST3 instrument: a short note at the
// track's hit frequency (settings[0].freq; C2 if it isn't set, where GM
// drum maps put the kick), sent with the track's tuning mode like any note.
void AudioEngine::percNoteOn(int t, uint32_t id, float gain, uint32_t offset) {
    if (t < 0 || t >= MAX_TRACKS || !plugins[t].instrument) return;
    vst3::Plugin& inst = *plugins[t].instrument;
    float freq = profiles[t].settings[0].freq;
    if (!(freq > 0.0f)) freq = 65.406f;
    // A blip still sounding is ended first, so its note-off can't cut the new one
    for (PercOff& o : percOffs)
        if (o.active && o.track == t && o.id == id) { inst.noteOff((int)offset, id); o.active = false; }
    inst.noteOn((int)offset, id, freq, std::clamp(gain * (100.0f / 127.0f), 0.0f, 1.0f));
    uint64_t due = sampleCounter + (uint64_t)std::max(1.0f, PERC_GATE * sampleRate);
    for (PercOff& o : percOffs) {
        if (o.active) continue;
        o = {true, t, id, due};
        return;
    }
    inst.noteOff((int)offset, id);   // no room to wait: end it straight away
}

// Ends the perc notes due by the start of this segment, and shortens the
// segment to end where the next one is due.
uint32_t AudioEngine::firePercOffs(uint32_t pos, uint32_t len) {
    for (PercOff& o : percOffs) {
        if (!o.active) continue;
        if (o.due <= sampleCounter) {
            if (plugins[o.track].instrument) plugins[o.track].instrument->noteOff((int)pos, o.id);
            o.active = false;
        } else if (o.due - sampleCounter < len) {
            len = (uint32_t)(o.due - sampleCounter);
        }
    }
    return len;
}

// Sends every automation lane's value to its plugin over the segment, one
// point every AUTO_STEP frames (plugins smooth between them), whenever it
// has changed.
void AudioEngine::applyAutomation(uint32_t pos, uint32_t len) {
    constexpr uint32_t AUTO_STEP = 64;
    std::unique_lock<std::mutex> lock(g_automationMutex, std::try_to_lock);
    if (!lock.owns_lock()) return;
    for (int t = 0; t < MAX_TRACKS && t < (int)g_automation.size(); t++) {
        for (AutoLane& lane : g_automation[t]) {
            if (lane.points.empty() || lane.held) continue;
            vst3::Plugin* p = plugin(t, lane.plugin);
            if (!p) continue;
            for (uint32_t i = 0; i < len; i += AUTO_STEP) {
                double beat = beatAtSample(sampleCounter + i);
                float v = lane.valueAt(beat);
                if (lane.sentEpoch == autoEpoch && std::abs(v - lane.lastSent) < 1e-5f) continue;
                p->setParameter((int)(pos + i), lane.param, v);
                lane.lastSent = v;
                lane.sentEpoch = autoEpoch;
            }
        }
    }
}

// ======================================================
// ================ PARALLEL TRACK CHAINS ================
// ======================================================
//
// Each block, the tracks whose plugins need running are a job. The audio
// thread publishes it, wakes some workers, and then takes tracks from it
// itself; whoever is free takes the next one (slowest first). It returns
// once every track is done. The tracks don't share anything until the mix,
// and every plugin instance is only ever run by one thread at a time.

struct AudioEngine::Workers {
    AudioEngine* engine = nullptr;
    std::vector<pthread_t> threads;   // through JACK: its handles, joined with jack_client_stop_thread
    bool viaJack = false;
    sem_t wake;
    std::atomic<bool> quit{false};

    // Each worker's scheduling as it sees it (its priority, or -1 if it isn't
    // realtime), reported until startWorkers() has settled them
    std::array<std::atomic<int>, MAX_TRACKS> rtPrio{};
    std::atomic<bool> settled{false};
    struct Arg { Workers* w; int index; };
    std::array<Arg, MAX_TRACKS> args{};

    // The job. `claim` packs {generation:32, next:16, count:16}, so a
    // thread can only take a track of the job it read; the fields below are
    // written before the job is published and not again until it's done.
    std::atomic<uint64_t> claim{0};
    std::atomic<int> remaining{0};
    std::array<int, MAX_TRACKS> tasks{};
    uint32_t n = 0;
    vst3::Transport transport;

    bool take(int& track) {
        uint64_t w = claim.load(std::memory_order_acquire);
        for (;;) {
            const uint32_t next = (uint32_t)(w >> 16) & 0xffff, count = (uint32_t)w & 0xffff;
            if (next >= count) return false;
            const uint64_t taken = (w & ~(0xffffull << 16)) | ((uint64_t)(next + 1) << 16);
            if (claim.compare_exchange_weak(w, taken, std::memory_order_acq_rel,
                                            std::memory_order_acquire)) {
                track = tasks[next];
                return true;
            }
        }
    }

    void runAvailable() {
        int t;
        while (take(t)) {
            engine->runChain(t, n, transport);
            remaining.fetch_sub(1, std::memory_order_release);
        }
    }

    static int ownPriority() {
        const int policy = sched_getscheduler(0) & ~SCHED_RESET_ON_FORK;
        if (policy != SCHED_FIFO && policy != SCHED_RR) return -1;
        sched_param sp{};
        sched_getparam(0, &sp);
        return sp.sched_priority;
    }

    static void* main(void* arg) {
        Arg& a = *static_cast<Arg*>(arg);
        Workers& w = *a.w;
        pthread_setname_np(pthread_self(), "sonnote-fx");
#if defined(__x86_64__) || defined(__i386__)
        _mm_setcsr(_mm_getcsr() | 0x8040);   // flush denormals to zero, as plugins expect
#endif
        while (!w.settled.load(std::memory_order_acquire) && !w.quit.load(std::memory_order_acquire)) {
            w.rtPrio[a.index].store(ownPriority(), std::memory_order_release);
            usleep(2000);
        }
        for (;;) {
            while (sem_wait(&w.wake) != 0 && errno == EINTR) {}
            if (w.quit.load(std::memory_order_acquire)) break;
            w.runAvailable();
        }
        return nullptr;
    }
};

// Records the audio thread's realtime priority (now and then: the server can
// make it realtime after the first cycles), for the workers to match
void AudioEngine::noteAudioPriority() {
    // Every cycle until it's realtime, then every 256th
    if (audioPrio.load(std::memory_order_relaxed) > 0 && (audioPrioCheck++ & 255) != 0) return;
    audioPrio.store(Workers::ownPriority(), std::memory_order_relaxed);
}

// Stops and joins a pool that the audio thread no longer sees
static void joinWorkers(AudioEngine::Workers& w, jack_client_t* client);

void AudioEngine::startWorkers(int count) {
    stopWorkers();
    if (count < 0) {
        // One per spare physical core (assuming 2 threads per core); the
        // audio thread is one of the cores
        const int hw = (int)std::thread::hardware_concurrency();
        count = std::clamp(hw / 2 - 1, 0, 6);
    }
    count = std::min(count, MAX_TRACKS - 1);
    if (count <= 0) return;
    jack_client_t* client = jack ? jack->client : nullptr;

    // Made and checked here, out of the audio thread's sight; it only sees
    // them once they're ready (below)
    auto w = std::make_unique<Workers>();
    w->engine = this;
    sem_init(&w->wake, 0, 0);
    w->viaJack = client != nullptr;
    for (int i = 0; i < count; i++) {
        w->args[i] = {w.get(), i};
        w->rtPrio[i] = -2;   // not reported yet
        pthread_t tid;
        int err = client ? jack_client_create_thread(client, &tid, 0, 0, &Workers::main, &w->args[i])
                         : pthread_create(&tid, nullptr, &Workers::main, &w->args[i]);
        if (err != 0) {
            std::cerr << "Couldn't start audio worker thread " << i << "\n";
            break;
        }
        w->threads.push_back(tid);
    }
    if (w->threads.empty()) { sem_destroy(&w->wake); return; }

    // Under JACK they have to be realtime at the audio thread's priority:
    // the audio thread waits on them, so one that's lower could be preempted
    // by what the audio thread outranks, or not run at all. Ask with -1
    // first, which PipeWire takes as "its realtime priority" (the one the
    // audio thread has); real JACK wants the number. (PipeWire's libjack
    // gives garbage for jack_client_real_time_priority(), and turns other
    // numbers into other priorities: 20 came out as 1.) Offline, ordinary
    // threads are fine.
    bool ok = !client;
    if (client) {
        auto allMatch = [&](int waitMs) {
            for (int ms = 0;; ms += 2) {
                const int want = audioPrio.load(std::memory_order_relaxed);
                bool all = want > 0;
                for (size_t i = 0; i < w->threads.size(); i++)
                    if (w->rtPrio[i].load(std::memory_order_acquire) < want) all = false;
                if (all || ms >= waitMs) return all;
                usleep(2000);
            }
        };
        for (int prio : {-1, jack_client_real_time_priority(client)}) {
            for (size_t i = 0; i < w->threads.size(); i++)
                if (w->rtPrio[i].load() < audioPrio.load()) jack_acquire_real_time_scheduling(w->threads[i], prio);
            if ((ok = allMatch(500))) break;
        }
    }
    w->settled.store(true, std::memory_order_release);
    if (!ok) {
        std::cerr << "Audio worker threads couldn't get the audio thread's realtime priority ("
                  << audioPrio.load() << "); processing tracks on the audio thread alone\n";
        joinWorkers(*w, client);
        return;
    }
    std::lock_guard<std::mutex> lock(processMutex);   // the callback skips (silent) for this moment
    workers = std::move(w);
}

static void joinWorkers(AudioEngine::Workers& w, jack_client_t* client) {
    w.quit.store(true, std::memory_order_release);
    for (size_t i = 0; i < w.threads.size(); i++) sem_post(&w.wake);
    for (pthread_t tid : w.threads) {
        if (w.viaJack && client) jack_client_stop_thread(client, tid);
        else pthread_join(tid, nullptr);
    }
    sem_destroy(&w.wake);
}

void AudioEngine::stopWorkers() {
    std::unique_ptr<Workers> w;
    {
        std::lock_guard<std::mutex> lock(processMutex);   // not mid-block
        w = std::move(workers);
    }
    if (w) joinWorkers(*w, jack ? jack->client : nullptr);
}

int AudioEngine::workerCount() const { return workers ? (int)workers->threads.size() : 0; }

static bool silentBuf(const float* x, uint32_t n) {
    for (uint32_t i = 0; i < n; i++)
        if (x[i] != 0.0f) return false;
    return true;
}

static uint64_t nowNs() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

// One track's instrument and effects, on its bus. Runs on the audio thread
// or a worker; it touches only this track's plugins, bus, scratch and run.
void AudioEngine::runChain(int t, uint32_t n, const vst3::Transport& tr) {
    const uint64_t start = nowNs();
    TrackPlugins& tp = plugins[t];
    float* L = busL(t);
    float* R = busR(t);
    float* inL = fxScratch.data() + (size_t)t * 2 * MAX_BLOCK;
    float* inR = inL + MAX_BLOCK;
    if (tp.instrument) tp.instrument->process(nullptr, nullptr, L, R, (int)n, tr);
    for (auto& fx : tp.effects) {
        std::copy_n(L, n, inL);
        std::copy_n(R, n, inR);
        std::fill_n(L, n, 0.0f);
        std::fill_n(R, n, 0.0f);
        fx->process(inL, inR, L, R, (int)n, tr);
    }
    float peak = 0.0f;
    for (uint32_t i = 0; i < n; i++) peak = std::max(peak, std::max(std::fabs(L[i]), std::fabs(R[i])));
    TrackRun& run = trackRun[t];
    run.silentFrames = peak < SILENT_PEAK ? run.silentFrames + n : 0;
    run.costNs = nowNs() - start;
}

void AudioEngine::processPlugins(uint32_t n, uint64_t blockStart) {
    vst3::Transport tr;
    tr.playing = isPlaying;
    tr.beat = beatAtSample(blockStart);
    tr.tempo = tempoMap.bpmAt(tr.beat);
    tr.samplePos = (int64_t)blockStart;

    // Which tracks need running
    const uint64_t hold = (uint64_t)(SLEEP_AFTER * sampleRate);
    std::array<int, MAX_TRACKS> tasks;
    int count = 0, sleeping = 0;
    for (int t = 0; t < MAX_TRACKS; t++) {
        TrackPlugins& tp = plugins[t];
        if (!tp.instrument && tp.effects.empty()) continue;
        TrackRun& run = trackRun[t];
        bool input = !silentBuf(busL(t), n) || !silentBuf(busR(t), n);
        uint64_t tail = 0;
        auto look = [&](vst3::Plugin& p) {
            input = input || p.hasPendingInput();
            const uint32_t s = p.tailSamples();
            tail = (s == UINT32_MAX || tail == UINT64_MAX) ? UINT64_MAX : tail + s;
        };
        if (tp.instrument) look(*tp.instrument);
        for (auto& fx : tp.effects) look(*fx);
        if (input) run.quietFrames = 0;
        const bool asleep = !input && tail != UINT64_MAX && run.quietFrames >= std::max(hold, tail) &&
                            run.silentFrames >= hold;
        if (!input) run.quietFrames += n;
        if (asleep) { sleeping++; continue; }   // its bus is silent already
        tasks[count++] = t;
    }
    sleepingTracks.store(sleeping, std::memory_order_relaxed);

    // (Some plugins share state between their instances, such as random
    // generators, so which order tracks run in changes their output
    // slightly. Exports weren't sample-identical run to run before either:
    // plugins carry their state from one to the next.)
    if (!workers || count < 2) {
        for (int k = 0; k < count; k++) runChain(tasks[k], n, tr);
        return;
    }

    // Slowest first, so the last to finish isn't a slow one started late
    for (int i = 1; i < count; i++)
        for (int k = i; k > 0 && trackRun[tasks[k - 1]].costNs < trackRun[tasks[k]].costNs; k--)
            std::swap(tasks[k], tasks[k - 1]);

    Workers& w = *workers;
    std::copy_n(tasks.begin(), count, w.tasks.begin());
    w.n = n;
    w.transport = tr;
    w.remaining.store(count, std::memory_order_relaxed);
    const uint64_t gen = (w.claim.load(std::memory_order_relaxed) >> 32) + 1;
    w.claim.store((gen << 32) | (uint64_t)count, std::memory_order_release);
    const int wake = std::min<int>(count - 1, (int)w.threads.size());
    for (int i = 0; i < wake; i++) sem_post(&w.wake);
    w.runAvailable();
    // The rest are being run right now; they finish soon
    while (w.remaining.load(std::memory_order_acquire) > 0) {
#if defined(__x86_64__) || defined(__i386__)
        _mm_pause();
#endif
    }
}

// ======================================================
// =================== VST3 PLUGINS ======================
// ======================================================

bool AudioEngine::setInstrument(int track, const std::string& name, std::string& status) {
    if (track < 0 || track >= MAX_TRACKS) return false;
    std::unique_ptr<vst3::Plugin> plugin;
    {
        std::lock_guard<std::mutex> lock(processMutex);
        auto& cur = plugins[track].instrument;
        if (name.empty() ? !cur : (cur && cur->query() == name)) return true;   // nothing to do
    }
    if (!name.empty()) {
        std::string error;
        plugin = vst3::Plugin::load(name, true, sampleRate, (int)MAX_BLOCK, error);
        if (!plugin) { status = error; return false; }
        plugin->setTuning(plugins[track].tuning);
        status = "Track " + std::to_string(track + 1) + ": " + plugin->name();
    }
    {
        std::lock_guard<std::mutex> lock(processMutex);
        std::swap(plugins[track].instrument, plugin);
    }
    return true;   // the old one (if any) goes here, outside the lock
}

bool AudioEngine::setEffects(int track, const std::vector<std::string>& names, std::string& status) {
    if (track < 0 || track >= MAX_TRACKS) return false;
    std::vector<std::unique_ptr<vst3::Plugin>> old;
    {
        std::lock_guard<std::mutex> lock(processMutex);
        old = std::move(plugins[track].effects);
        plugins[track].effects.clear();
    }
    std::vector<std::unique_ptr<vst3::Plugin>> chain;
    bool ok = true;
    for (const std::string& name : names) {
        auto same = std::find_if(old.begin(), old.end(),
                                 [&](const auto& p) { return p && p->query() == name; });
        if (same != old.end()) { chain.push_back(std::move(*same)); continue; }
        std::string error;
        auto p = vst3::Plugin::load(name, false, sampleRate, (int)MAX_BLOCK, error);
        if (p) chain.push_back(std::move(p));
        else { status = error; ok = false; }
    }
    if (ok) status = "Track " + std::to_string(track + 1) + ": " + std::to_string(chain.size()) + " effect(s)";
    {
        std::lock_guard<std::mutex> lock(processMutex);
        plugins[track].effects = std::move(chain);
    }
    return ok;   // effects no longer in the chain are freed here
}

bool AudioEngine::addEffect(int track, const std::string& name, std::string& status) {
    if (track < 0 || track >= MAX_TRACKS) return false;
    std::string error;
    auto p = vst3::Plugin::load(name, false, sampleRate, (int)MAX_BLOCK, error);
    if (!p) { status = error; return false; }
    status = p->name() + " added to track " + std::to_string(track + 1);
    std::lock_guard<std::mutex> lock(processMutex);
    plugins[track].effects.push_back(std::move(p));
    return true;
}

void AudioEngine::removeEffect(int track, int index) {
    if (track < 0 || track >= MAX_TRACKS) return;
    std::unique_ptr<vst3::Plugin> gone;   // freed outside the lock
    std::lock_guard<std::mutex> lock(processMutex);
    auto& fx = plugins[track].effects;
    if (index < 0 || index >= (int)fx.size()) return;
    gone = std::move(fx[index]);
    fx.erase(fx.begin() + index);
}

void AudioEngine::swapEffects(int track, int a, int b) {
    if (track < 0 || track >= MAX_TRACKS) return;
    std::lock_guard<std::mutex> lock(processMutex);
    auto& fx = plugins[track].effects;
    if (a < 0 || b < 0 || a >= (int)fx.size() || b >= (int)fx.size()) return;
    std::swap(fx[a], fx[b]);
}

void AudioEngine::clearPlugins(int track) {
    if (track < 0 || track >= MAX_TRACKS) return;
    TrackPlugins gone;
    {
        std::lock_guard<std::mutex> lock(processMutex);
        std::swap(gone.instrument, plugins[track].instrument);
        std::swap(gone.effects, plugins[track].effects);
        plugins[track].tuning = vst3::TuningMode::PerNote;
    }
}

void AudioEngine::swapTrackPlugins(int a, int b) {
    if (a == b || a < 0 || b < 0 || a >= MAX_TRACKS || b >= MAX_TRACKS) return;
    std::lock_guard<std::mutex> lock(processMutex);
    std::swap(plugins[a], plugins[b]);
}

void AudioEngine::setTuning(int track, vst3::TuningMode m) {
    if (track < 0 || track >= MAX_TRACKS) return;
    std::lock_guard<std::mutex> lock(processMutex);
    plugins[track].tuning = m;
    if (plugins[track].instrument) plugins[track].instrument->setTuning(m);
}

vst3::Plugin* AudioEngine::instrument(int track) {
    return track >= 0 && track < MAX_TRACKS ? plugins[track].instrument.get() : nullptr;
}

vst3::Plugin* AudioEngine::plugin(int track, int which) {
    if (track < 0 || track >= MAX_TRACKS) return nullptr;
    TrackPlugins& tp = plugins[track];
    if (which == AUTO_INSTRUMENT) return tp.instrument.get();
    return which >= 1 && which <= (int)tp.effects.size() ? tp.effects[which - 1].get() : nullptr;
}

void AudioEngine::syncPluginControllers() {
    for (TrackPlugins& tp : plugins) {
        if (tp.instrument) tp.instrument->syncController();
        for (auto& fx : tp.effects) fx->syncController();
    }
}

std::vector<vst3::Plugin*> AudioEngine::effects(int track) {
    std::vector<vst3::Plugin*> out;
    if (track >= 0 && track < MAX_TRACKS)
        for (auto& p : plugins[track].effects) out.push_back(p.get());
    return out;
}

bool AudioEngine::loadPluginState(vst3::Plugin* p, const std::vector<uint8_t>& state) {
    if (!p || state.empty()) return false;
    std::lock_guard<std::mutex> lock(processMutex);
    return p->loadState(state);
}

// ======================================================
// ====================== EXPORT WAV =====================
// ======================================================
//
// This uses libsndfile and DOES NOT TOUCH JACK or RT threads.
// Purely offline rendering.
//

bool AudioEngine::exportWav(const char* path, EventTree* events, float startBeat, float endBeat,
                            float tailSeconds)
{
    SF_INFO info{};
    info.samplerate = (int)sampleRate;
    info.channels   = 2;
    info.format     = SF_FORMAT_WAV | SF_FORMAT_FLOAT;
    SNDFILE* snd = sf_open(path, SFM_WRITE, &info);
    if (!snd) {
        std::cerr << "Failed to open " << path << " for writing\n";
        return false;
    }

    // From here the JACK callback outputs silence and this thread runs the
    // engine: the queued messages below are applied by the first block.
    std::lock_guard<std::mutex> lock(processMutex);
    bool wasRecording = recRequested;
    recRequested = false;
    exporting = true;
    trackRun = {};   // every track starts awake, whatever was playing before
    auto eachPlugin = [this](auto fn) {
        for (TrackPlugins& tp : plugins) {
            if (tp.instrument) fn(*tp.instrument);
            for (auto& fx : tp.effects) fn(*fx);
        }
    };
    eachPlugin([](vst3::Plugin& p) { p.setOffline(true); });

    setEvents(events);
    resetSampleCounter(startBeat, startBeat, -1.0);   // no loop
    setPlayState(true);

    adoptTempoMap();   // this thread is the audio thread now
    const uint64_t playFrames = (uint64_t)std::max(0.0, sampleAtBeat(endBeat) - sampleAtBeat(startBeat));
    const uint64_t totalFrames = playFrames + (uint64_t)(tailSeconds * sampleRate);

    constexpr uint32_t BLOCK = 256;
    float L[BLOCK], R[BLOCK], frames[2 * BLOCK];
    bool stopped = false;
    for (uint64_t done = 0; done < totalFrames;) {
        // Stop the transport at the end so releases and effect tails ring out
        if (!stopped && done >= playFrames) {
            setPlayState(false);
            stopped = true;
        }
        uint32_t n = (uint32_t)std::min<uint64_t>(BLOCK, totalFrames - done);
        if (!stopped) n = (uint32_t)std::min<uint64_t>(n, playFrames - done);   // stop exactly at the end
        processAudio(L, R, nullptr, n);
        for (uint32_t i = 0; i < n; i++) {
            frames[2 * i]     = L[i];
            frames[2 * i + 1] = R[i];
        }
        sf_writef_float(snd, frames, n);
        done += n;
    }
    if (!stopped) setPlayState(false);
    recRequested = wasRecording;
    exporting = false;
    eachPlugin([](vst3::Plugin& p) { p.setOffline(false); });

    sf_close(snd);
    return true;
}
