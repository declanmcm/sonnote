#include <SDL.h>
#include "vulkan_renderer.hpp"
#include <cstdio>
#include <vector>
#include <algorithm>
#include <sstream>
#include <fstream>
#include <cmath>
#include <numeric>
#include <cstring>
#include <string>
#include <map>
#include <thread>
#include <set>
#include <deque>
#include <filesystem>
#include <mutex>
#include <memory>
#include <tuple>
#include <iostream>
#include <chrono>
#include <sndfile.h>
#include <fftw3.h>
#include "parser.hpp"
#include "midi.hpp"
#include "audio_engine.hpp"
#include "utils.hpp"
#include "ui.hpp"
#include "animation.hpp"
#include "spectrogram.hpp"

#if defined(__APPLE__)
  #define GL_SILENCE_DEPRECATION
  #include <OpenGL/gl3.h>
#else
  #include <GL/gl.h>
  #include <GL/glu.h>
#endif

double b;
double t;
bool empty = true;
float inputFreq = 0.0f;
float ref = 440.0f;

enum class TrackType : int32_t { Standard = 0, Audio = 1, Perc = 2 };

// What automation mode shows for a track (Track::autoPlugin): nothing, the
// velocity of its notes / blips, its gain (AUTO_TRACK_GAIN) or a parameter
// of one of its plugins (AUTO_INSTRUMENT or the k-th effect, see AutoLane).
constexpr int AUTO_NONE     = -2;
constexpr int AUTO_VELOCITY = -1;

struct Track {
    std::string name;
    TrackType   type  = TrackType::Standard;
    ui::Color   color;
    bool        mute  = false;
    bool        solo  = false;
    bool        armed = false;   // record enabled (audio tracks only)
    float       gainDb = 0.0f;   // the fader; PdHost::MIN_DB = silent. A gain lane with points overrides it
    float       faderDb = 0.0f;  // what the fader shows: gainDb, or the gain lane's value at the playhead
    std::string pdPatch;         // resolved against PdHost::patchDir; "" = no patch
    Profile     profile;         // built-in synth settings (perc tracks use freq/hold)

    // VST3 plugins (the loaded instances live in AudioEngine)
    std::string vstInstrument;   // name or path; "" = none
    std::string vstEffects;      // comma-separated names, in processing order
    int         tuning = 0;      // vst3::TuningMode used for the instrument
    // Plugin settings: filled in just before saving and read from files,
    // applied (and cleared) when the plugins are loaded
    std::vector<uint8_t> instrumentState;
    std::vector<std::vector<uint8_t>> effectStates;

    // Lane shown in automation mode, picked with the button on the track's row
    int         autoPlugin = AUTO_VELOCITY;
    uint32_t    autoParam  = 0;
    std::string autoName;        // e.g. "Vital: Filter 1 Cutoff"
};

// Name of the lane automation mode shows for a track
static std::string autoTargetName(const Track& t) {
    if (t.autoPlugin == AUTO_VELOCITY && t.type != TrackType::Audio) return "Velocity";
    if (t.autoPlugin == AUTO_TRACK_GAIN) return "Gain";
    if (t.autoPlugin >= 0) return t.autoName.empty() ? "Parameter " + std::to_string(t.autoParam) : t.autoName;
    return "(none)";
}

// Velocity (0-1, i.e. MIDI velocity / 127) <-> the gain notes and blips
// keep (Event::gainDb). Velocity 100 is 0 dB, so files from before velocity
// play as they did.
static float gainDbToVelocity(float db) {
    return std::clamp(PdHost::dbToGain(db) * (100.0f / 127.0f), 0.0f, 1.0f);
}
static float velocityToGainDb(float v) {
    if (v <= 0.0f) return PdHost::MIN_DB;
    return std::max(PdHost::MIN_DB, 20.0f * std::log10(v * (127.0f / 100.0f)));
}

// ---- Automation points (hold g_automationMutex while changing them) ----

// Puts a point at `beat`, replacing one already there. Returns its index.
static size_t putAutoPoint(std::vector<AutoPoint>& pts, float beat, float value) {
    value = std::clamp(value, 0.0f, 1.0f);
    auto it = std::lower_bound(pts.begin(), pts.end(), beat,
                               [](const AutoPoint& p, float b) { return p.beat < b; });
    if (it != pts.end() && std::abs(it->beat - beat) < 1e-6f) it->value = value;
    else it = pts.insert(it, {beat, value});
    return (size_t)(it - pts.begin());
}

// Removes the points strictly between beats a and b (either order)
static void eraseAutoPoints(std::vector<AutoPoint>& pts, float a, float b) {
    float lo = std::min(a, b), hi = std::max(a, b);
    pts.erase(std::remove_if(pts.begin(), pts.end(),
                             [&](const AutoPoint& p) { return p.beat > lo + 1e-6f && p.beat < hi - 1e-6f; }),
              pts.end());
}

// Drops the points strictly between beats a and b that the line between
// their neighbours already passes within `tol` of, so a drawn or recorded
// stretch keeps its shape with far fewer points.
static void simplifyAutoPoints(std::vector<AutoPoint>& pts, float a, float b, float tol) {
    float lo = std::min(a, b), hi = std::max(a, b);
    std::vector<AutoPoint> out;
    size_t kept = SIZE_MAX;   // index in pts of the last point kept
    for (size_t i = 0; i < pts.size(); i++) {
        bool inside = pts[i].beat > lo + 1e-6f && pts[i].beat < hi - 1e-6f;
        if (inside && kept != SIZE_MAX && i + 1 < pts.size()) {
            // Could everything since the last kept point be a straight line to the next one?
            const AutoPoint& k = pts[kept];
            const AutoPoint& n = pts[i + 1];
            float span = n.beat - k.beat;
            bool fits = true;
            for (size_t j = kept + 1; j <= i && fits; j++) {
                float lerp = span > 1e-9f ? k.value + (n.value - k.value) * (pts[j].beat - k.beat) / span : n.value;
                fits = std::abs(lerp - pts[j].value) < tol;
            }
            if (fits) continue;
        }
        out.push_back(pts[i]);
        kept = i;
    }
    pts = std::move(out);
}

static AutoLane* findAutoLane(int t, int plugin, uint32_t param) {
    if (t < 0 || t >= (int)g_automation.size()) return nullptr;
    for (AutoLane& l : g_automation[t])
        if (l.plugin == plugin && l.param == param) return &l;
    return nullptr;
}

// The lane for a parameter, added if it doesn't exist yet. Adding one can
// move the others, so don't keep pointers to lanes across calls.
static AutoLane* ensureAutoLane(int t, int plugin, uint32_t param, const std::string& name) {
    if (t < 0 || t >= (int)g_automation.size()) return nullptr;
    if (AutoLane* l = findAutoLane(t, plugin, param)) {
        if (l->name.empty()) l->name = name;
        return l;
    }
    std::lock_guard<std::mutex> lock(g_automationMutex);
    AutoLane lane;
    lane.plugin = plugin;
    lane.param = param;
    lane.name = name;
    g_automation[t].push_back(std::move(lane));
    return &g_automation[t].back();
}

// The names in a comma-separated list, trimmed, without empty ones
static std::vector<std::string> splitNames(const std::string& list) {
    std::vector<std::string> out;
    std::stringstream ss(list);
    std::string item;
    while (std::getline(ss, item, ',')) {
        size_t a = item.find_first_not_of(" \t"), b = item.find_last_not_of(" \t");
        if (a != std::string::npos) out.push_back(item.substr(a, b - a + 1));
    }
    return out;
}

// Every track, in panel order. Notes and perc blips refer to their track by
// index (Event::profile), which is also the track's Pd slot.
std::vector<Track> g_tracks;
int g_currentTrack = 0;

static const ui::Color TRACK_PALETTE[] = {
    {0.47f, 0.47f, 1.00f},   // blue (the old note colour)
    {0.35f, 0.80f, 0.45f},   // green
    {0.95f, 0.45f, 0.60f},   // pink
    {0.30f, 0.80f, 0.85f},   // cyan
    {0.75f, 0.50f, 0.95f},   // purple
    {0.90f, 0.85f, 0.35f},   // yellow
    {0.55f, 0.75f, 0.30f},   // olive
    {0.95f, 0.55f, 0.90f},   // magenta
    {0.60f, 0.65f, 0.75f},   // slate
    {0.40f, 0.60f, 0.90f},   // steel blue
};
constexpr int TRACK_PALETTE_SIZE = sizeof(TRACK_PALETTE) / sizeof(TRACK_PALETTE[0]);

static ui::Color trackColor(int i) {
    if (i >= 0 && i < (int)g_tracks.size()) return g_tracks[i].color;
    return TRACK_PALETTE[0];
}

static TrackType currentTrackType() {
    if (g_currentTrack >= 0 && g_currentTrack < (int)g_tracks.size())
        return g_tracks[g_currentTrack].type;
    return TrackType::Standard;
}

// Indices of all tracks of one type, in panel order.
static std::vector<int> tracksOfType(TrackType type) {
    std::vector<int> out;
    for (int i = 0; i < (int)g_tracks.size(); i++)
        if (g_tracks[i].type == type) out.push_back(i);
    return out;
}

// Track that new notes go on: the current track if it's a standard one,
// otherwise the first standard track. -1 if there are none.
static int noteTargetTrack() {
    if (currentTrackType() == TrackType::Standard) return g_currentTrack;
    std::vector<int> standard = tracksOfType(TrackType::Standard);
    return standard.empty() ? -1 : standard[0];
}

// Hotkeys 1-9 and 0 target the first ten tracks. Returns -1 for other keys.
static int hotkeyTrack(char key) {
    if (key >= '1' && key <= '9') return key - '1';
    if (key == '0') return 9;
    return -1;
}

static const char* trackTypeName(TrackType t) {
    switch (t) {
        case TrackType::Audio: return "Audio";
        case TrackType::Perc:  return "Perc";
        default:               return "Standard";
    }
}

// A fresh track. `index` picks its colour; `ofType` (how many tracks of this
// type already exist) numbers its name.
static Track makeTrack(TrackType type, int index, int ofType) {
    Track t;
    t.type  = type;
    t.name  = std::string(trackTypeName(type)) + " " + std::to_string(ofType + 1);
    t.color = TRACK_PALETTE[index % TRACK_PALETTE_SIZE];

    OSCSettings osc = {WaveformType::Sine, 0.2f, 0.2f, 0.7f, 0.025f, 0.16f};
    for (int j = 0; j < 3; j++) t.profile.settings[j] = osc;
    t.profile.settings[1].gain = 0.0f;
    t.profile.settings[2].gain = 0.0f;
    return t;
}

// Default Pd patch names for perc tracks: "perc-1", "perc-2", ... Each perc
// track gets its own file, so each has its own sound and gain.
static std::string percPatchName(int n) { return "perc-" + std::to_string(n); }

// Lowest-numbered default perc patch that no track uses yet.
static std::string freePercPatchName(const std::vector<Track>& tracks) {
    for (int n = 1;; n++) {
        std::string name = percPatchName(n);
        bool used = std::any_of(tracks.begin(), tracks.end(),
                                [&](const Track& t) { return t.pdPatch == name; });
        if (!used) return name;
    }
}

// Starter sound for a perc patch name: "perc-1" is a kick, "perc-2" a snare, ...
static int percVariant(const std::string& name) {
    if (name.rfind("perc-", 0) == 0) return std::max(0, std::atoi(name.c_str() + 5) - 1);
    return 0;
}

const uint16_t audioBufferSize = 4096;
float audioIn[audioBufferSize];
float pendingAudioOut[audioBufferSize];
float audioOut[audioBufferSize];
int audioOuti = 0;
int audioi = 0;
bool newAudioIn = false;
bool newAudioOut = false;

struct ProfileDisplaySettings {

};

float c4 = 220.0f * std::pow(2.0f, 3.0/12.0);

// Map octave -> frequency (C4 at octave 4)
static inline float octave_to_freq(float octave) {
    return c4 * std::pow(2.0f, octave - 4.0f);
}

static inline float freq_to_octave(float freq) {
  return std::log2(freq / c4) + 4.0f;
}

static inline float ratio_to_freq(Ratio ratio) {
  return ratio.eval() * ref;
}

static inline float ratio_to_octave(Ratio ratio) {
  return freq_to_octave(ratio_to_freq(ratio));
}

struct Sequence {
  int first;
  uint32_t ref;
  std::vector<uint32_t> seq;
};

std::vector<int> extractHRange(char* in) {
  bool noVal = true;
  int a, b;
  bool dash = false;
  std::vector<int> newRange;
  while (in[0] != '\0') {
    if (dash) {
      b = getInt(in, noVal);
      if (noVal)
        break;
      int i = a;
      while (i <= b) {
        newRange.push_back(std::pow(2, i)); i++;
      }
    } else {
      a = getInt(in, noVal);
      if (noVal)
        break;
    }
    if (in[0] == '-')
      dash = true;
    else if (in[0] == ',')
      dash = false;
    else
      break;
    in++;
  }
  return newRange;
}

bool isPow2(uint32_t n) {
  int count = 0;
  for (int i = 0; i < 32; i++) {
    if ((n & (1 << i)) == (uint32_t)(1 << i))
      count++;
  }
  return count == 1;
}

std::vector<uint32_t> extractARange(char* in) {
  bool noVal = true;
  int a, b;
  a = -1;
  bool dash = false;
  std::vector<uint32_t> newRange;
  while (in[0] != '\0') {
    if (dash) {
      b = getInt(in, noVal);
      uint32_t i = a;
      while (i <= (uint32_t)b) {
        if (!isPow2(i))
          newRange.push_back(i);
        i++;
      }
      a = -1;
    } else {
      a = getInt(in, noVal);
      if (noVal)
        break;
    }
    if (in[0] == '-')
      dash = true;
    else if (in[0] == ',') {
      if (!isPow2((uint32_t)a))
        newRange.push_back((uint32_t)a);
      a = -1;
      dash = false;
    } else {
      if (a != -1 && !isPow2(a))
        newRange.push_back((uint32_t)a);
      break;
    }
    in++;
  }
  return newRange;
}

// Compute greatest common divisor
int gcd(int a, int b) {
    return b == 0 ? std::abs(a) : gcd(b, a % b);
}

bool isPrime(int n) {
  if (n != 2 && n % 2 == 0) {
    return false;
  } else if (n != 3 && n % 3 == 0) {
    return false;
  } else {
    int i = n / 2;
    while (i > 1) {
      if (n % i == 0)
        return false;
      i--;
    }
  }
  return true;
}

std::vector<uint32_t> getPrimeFactors(int n) {
  int current = n;
  int i = 2;
  std::vector<uint32_t> res;
  while (current != 1) {
    if (isPrime(i)) {
      uint32_t count = 0;
      while (current % i == 0) {
        current = current / i;
        count++;
      }
      res.push_back(count);
    }
    i++;
  }
  return res;
}


uint32_t nextPrime(uint32_t n) {
  while (!isPrime(n)) n++;
  return n;
}

std::vector<uint32_t> getNumbersAtComplexity(uint32_t n, std::vector<std::vector<Sequence>> seqs, std::vector<uint32_t> excl) {
  std::vector<Sequence> current;
  std::vector<uint32_t> nums;
  nums.push_back(n);
  uint32_t p = 2;
  while (p < ((float)n / 2.0)) {
    uint16_t index = n - p - 4;
    uint32_t num = p;
    for (int i = 0; i < (int)seqs[index].size(); i++) {
      if (seqs[index][i].first != -1) {
        std::vector<uint32_t> newExcl;
        newExcl.reserve(seqs[index][i].seq.size() + excl.size());
        newExcl.insert(seqs[index][i].seq.end(), seqs[index][i].seq.begin(), seqs[index][i].seq.end());
        newExcl.insert(newExcl.end(), excl.begin(), excl.end());
        std::vector<uint32_t> minusPNumbers = getNumbersAtComplexity(seqs[index][i].ref, seqs, newExcl);
        for (int j = 0; j < (int)minusPNumbers.size(); j++) {
          nums.push_back(p * seqs[index][i].first * minusPNumbers[j]);
        }
      }
    }
    p = nextPrime(p);
  }
  seqs.push_back(current);
  return nums;
}

void computeComplexityOrder(int n) {
  std::vector<std::vector<uint32_t>> map;
  for (int i = 0; i < n; i++) {
    // Calculate all equivalently complex integers to i
    std::vector<uint32_t> toAdd;
    for (int j = 2; j < i; j++) {

    }
    for (int j = 1; j < i; j++) {
      // Compute possible equivalently complex intervals for j, i - j

    }
  }
}

// Convert float to simplified fraction
void floatToFraction(float value, int& num, int& den, int maxDen = 10000) {
    // Handle sign
    bool negative = value < 0;
    value = std::fabs(value);

    // Integer part
    int intPart = static_cast<int>(value);
    float fracPart = value - intPart;

    if (fracPart == 0.0f) {
        num = intPart;
        den = 1;
        if (negative) num = -num;
        return;
    }

    // Continued fraction algorithm
    float x = fracPart;
    int prevNum = 0, prevDen = 1;
    num = 1; den = 0;

    while (true) {
        int a = static_cast<int>(x);
        int tempNum = num, tempDen = den;
        num = a * num + prevNum;
        den = a * den + prevDen;

        if (den > maxDen) break;

        float approx = static_cast<float>(num) / den;
        if (std::fabs(approx - fracPart) < 1e-6f) break;

        prevNum = tempNum;
        prevDen = tempDen;
        x = 1.0f / (x - a);
    }

    num = intPart * den + num;
    if (negative) num = -num;

    // Simplify
    int g = gcd(num, den);
    num /= g;
   den /= g;
}

void readJump(char* jump, int& num, int& den, float& val) {
  int i = 0;
  int n = 0;
  while (jump[i] != '/' && jump[i] != '.') {
    n *= 10;
    n += jump[i] - 48;
    i++;
  }
  if (jump[i] == '.') {
    i++;
    float dec = 0.0f;
    int place = -1;
    while (jump[i] != '\0') {
      dec += std::pow(10, place) * (jump[i] - 48);
      i ++;
      place--;
    }
    val = n + dec;
    return;
  } else {
    num = n;
    n = 0;
    i++;
    while (jump[i] != '\0') {
      n *= 10;
      n += jump[i] - 48;
      i++;
    }
    den = n;
  }
}

// The Jump size: "a/b", or "a" for a/1, both whole numbers above 0 (spaces
// allowed). False for anything else, leaving `out` alone.
bool parseJump(const char* text, Ratio& out) {
  auto number = [](const char*& p, uint32_t& v) {
    while (*p == ' ') p++;
    if (*p < '0' || *p > '9') return false;
    uint64_t n = 0;
    while (*p >= '0' && *p <= '9') {
      n = n * 10 + (*p++ - '0');
      if (n > 1000000) return false;   // far past any useful interval
    }
    v = (uint32_t)n;
    while (*p == ' ') p++;
    return v > 0;
  };
  const char* p = text ? text : "";
  uint32_t num = 0, den = 1;
  if (!number(p, num)) return false;
  if (*p == '/') {
    p++;
    if (!number(p, den)) return false;
  }
  if (*p != '\0') return false;
  out = {num, den};
  return true;
}

Event* findNote(Event* current, Ratio value) {
  if (value.den == 99999999 && value.num == 99999999)
    return nullptr;
  while (current) {
    if (subtractR(current->ratio, value).num == 0)
      return current;
    current = next_type(current, EV_NOTE_START);
  }
  return nullptr;
}

Event* next(Event* ev) {
  Event* current = NULL;
  if (ev->right != NULL) {
    current = ev->right;
    while (current && current->left)
      current = current->left;
  } else if (ev->parent && ev->parent->left == ev) {
    current = ev->parent;
  } else if (ev->parent && ev->parent->right == ev) {
    current = ev->parent;
    while (current->parent && current->parent->right == current) {
      current = current->parent;
    }
    if (!current->parent)
      current = nullptr;
    else
      current = current->parent;
  }
  return current;   // runs on the audio thread too: no stdio here
}

Event* prev(Event* ev) {
  Event* current = NULL;
  if (ev->left != NULL) {
    current = ev->left;
    while (current && current->right)
      current = current->right;
  } else if (ev->parent && ev->parent->right == ev) {
    current = ev->parent;
  } else if (ev->parent && ev->parent->left == ev) {
    current = ev->parent;
    while (current->parent && current->parent->left == current) {
      current = current->parent;
    }
    if (!current->parent)
      current = nullptr;
    else
      current = current->parent;
  }
  return current;
}

Event* next_note(Event* ev) {
  if (ev)
    ev = next(ev);
  while (ev && !(ev->type == EV_NOTE_START || ev->type == EV_NOTE_END))
    ev = next(ev);
  return ev;
}

Event* next_type(Event* ev, int type) {
  if (ev)
    ev = next(ev);
  while (ev && ev->type != type)
    ev = next(ev);
  return ev;
}

Event* prev_type(Event* ev, int type) {
  if (ev)
    ev = prev(ev);
  while (ev && ev->type != type)
    ev = prev(ev);
  return ev;
}

Event* findBeatEv(Event* root, float v) {
  Event* current = root;
  while (current && current->left)   // start from the first event, not the root
    current = current->left;
  if (current && current->type != EV_BEAT)
    current = next_type(current, EV_BEAT);
  while (current) {
    if (std::abs(current->beat - v) < 1e-6)
      return current;
    current = next_type(current, EV_BEAT);
  }
  return nullptr;
}

// The song's tempo: what g_globalLanes[GLOBAL_TEMPO] and g_baseBpm (used when
// that lane is empty) add up to. Rebuilt by Canvas2D::applyTempo().
TempoMap g_tempoMap;
float g_baseBpm = 120.0f;

float calc_beat(float seconds) { return (float)g_tempoMap.beatAt(seconds); }
float calc_time(float beat)    { return (float)g_tempoMap.secondsAt(beat); }

struct MidiEvent {
    double tick;
    std::vector<uint8_t> data;
};

/*struct Rect {
    float x;
    float y;
    float w;
    float h;
    float r;
    float g;
    float b;
    float utility;
    int function;
};*/

struct Button {
    float x1;
    float y1;
    float x2;
    float y2;
    char* label;
    bool hit;
    float value;
    char* text;
};

struct CurrentBox {
    float x1;
    float y1;
    float x2;
    float y2;
};

#define F_MARGIN_PANEL 0
#define F_BORDER 1
#define F_NOTE_WINDOW 2
#define F_CONTROL_WINDOW 3
#define F_BUTTON_CW 4
#define F_SLIDER_CW 5
#define F_TEXT_BOX_CW 6
#define F_TEXT_BOXL_CW 7
#define F_SLIDER_P_CW 8

#define NW_HEIGHT 0.75f
#define CW_HEIGHT 0.1f
#define SW_HEIGHT 0.2f

constexpr int FFT_SIZE = 2048;
constexpr int HOP_SIZE = 512;
constexpr int NUM_BINS = FFT_SIZE / 2 + 1;

TextRenderer g_textRenderer;
VulkanDeviceContext g_deviceContext; // You'd need to populate this
VkRenderPass g_renderPass;           // Your main render pass

struct AudioData {
    int sampleRate = 0;
    std::vector<float> mono;   // [-1,1] float samples
};

inline AudioData loadWavMono(const std::string& path)
{
    SF_INFO info{};
    SNDFILE* f = sf_open(path.c_str(), SFM_READ, &info);
    if (!f) throw std::runtime_error("sf_open failed");

    std::vector<float> interleaved((size_t)info.frames * (size_t)info.channels);
    sf_readf_float(f, interleaved.data(), info.frames);
    sf_close(f);

    AudioData out;
    out.sampleRate = info.samplerate;
    out.mono.resize((size_t)info.frames);

    if (info.channels == 1) {
        out.mono = std::move(interleaved);
    } else {
        for (sf_count_t i = 0; i < info.frames; ++i) {
            double s = 0.0;
            for (int ch = 0; ch < info.channels; ++ch)
                s += interleaved[(size_t)i * info.channels + ch];
            out.mono[(size_t)i] = (float)(s / info.channels);
        }
    }
    return out;
}

struct SpectrogramState {
    bool loaded = false;
    float durationSeconds = 0.0f;
    int textureWidth = 0;   // columns
};

SpectrogramState spectrogram;

struct STFTMag {
    int sampleRate = 0;
    int fftSize = 0;
    int hopSize = 0;
    int numBins = 0;           // fftSize/2+1
    int numFrames = 0;
    std::vector<float> mag;    // flattened: mag[frame*numBins + bin]
    float highBin;
};

inline std::vector<float> makeHann(int n)
{
    std::vector<float> w(n);
    for (int i = 0; i < n; ++i)
        w[i] = 0.5f * (1.0f - cosf(2.0f * (float)M_PI * (float)i / (float)(n - 1)));
    return w;
}

inline void computeSTFT_FFTWn(
    const std::vector<float>& samples,
    float* outSamples,
    int sampleRate,
    int fftSize = 2048,
    int hopSize = 512
) {
  //printf("samples.size(): %d, fftSize: %d\n", (int)samples.size(), fftSize);
    if ((int)samples.size() < fftSize) throw std::runtime_error("audio too short for fftSize");

    STFTMag out;
    out.sampleRate = sampleRate;
    out.fftSize = fftSize;
    out.hopSize = hopSize;
    out.numBins = fftSize / 2 + 1;
    out.numFrames = ((int)samples.size() - fftSize) / hopSize + 1;
    out.mag.assign((size_t)out.numFrames * (size_t)out.numBins, 0.0f);

    auto windowFFT = makeHann(fftSize);

    std::vector<float> in((size_t)fftSize);
    std::vector<fftwf_complex> spec((size_t)out.numBins);
    std::vector<float> output((size_t)fftSize);
    std::vector<fftwf_complex> specExp((size_t)out.numBins);
    /*for (int i = 0; i < out.numBins; i++) {
      specExp[(size_t)i][0] = 0.0f;
      specExp[(size_t)i][1] = 0.0f;
    }*/

    fftwf_plan plan = fftwf_plan_dft_r2c_1d(
        fftSize, in.data(), spec.data(), FFTW_MEASURE
    );

    fftwf_plan reversePlan = fftwf_plan_dft_c2r_1d(
        fftSize, spec.data(), output.data(), FFTW_MEASURE
    );

    //printf("numbins: %d, numFrames: %d\n", out.numBins, out.numFrames);
    float resolution = sampleRate / audioBufferSize;
    for (int frame = 0; frame < out.numFrames; ++frame) {
        int offset = frame * hopSize;

        for (int i = 0; i < fftSize; ++i) {
          in[(size_t)i] = samples[(size_t)offset + (size_t)i] * windowFFT[(size_t)i];
          //printf("%f\n", in[(size_t)i]);
        }

        fftwf_execute(plan);

        for (int b = 0; b < out.numBins; ++b) {
            float freq = ((float)sampleRate * (float)b) / (float)audioBufferSize;
            float newFreqL = std::exp(freq);
            float newFreqR = std::exp(freq + resolution);
            float binL = newFreqL / resolution;
            float binR = newFreqR / resolution;
            int binLFloor = std::floor(binL);
            float fractionalL = binL - binLFloor;
            int binRCeil = std::ceil(binR);
            float fractionalR = binRCeil - binR;
            int max = binRCeil;
            if (max > out.numBins) max = out.numBins - 1;
            if (binLFloor > out.numBins) break;
            printf("numbins: %d\n", out.numBins);
            for (int nb = binLFloor; nb <= max; nb++) {
              if (nb == binLFloor) {
                specExp[(size_t)nb][0] += (1 - fractionalL) * spec[(size_t)b][0];
                specExp[(size_t)nb][1] += (1 - fractionalL) * spec[(size_t)b][1];
                specExp[(size_t)nb][0] /= 2;
                specExp[(size_t)nb][1] /= 2;
              } else if (nb == binLFloor + 1) {
                specExp[(size_t)nb][0] += fractionalL * spec[(size_t)b][0];
                specExp[(size_t)nb][1] += fractionalL * spec[(size_t)b][1];
                specExp[(size_t)nb][0] /= 2;
                specExp[(size_t)nb][1] /= 2;
              } else if (nb == binRCeil - 1) {
                specExp[(size_t)nb][0] += (1 - fractionalR) * spec[(size_t)b][0];
                specExp[(size_t)nb][1] += (1 - fractionalR) * spec[(size_t)b][1];
              } else if (nb == binRCeil)  {
                specExp[(size_t)nb][0] += (1 - fractionalR) * spec[(size_t)b][0];
                specExp[(size_t)nb][1] += (1 - fractionalR) * spec[(size_t)b][1];
              } else {
                specExp[(size_t)nb][0] = spec[(size_t)b][0];
                specExp[(size_t)nb][1] = spec[(size_t)b][1];
              }
            }
           // printf("frame, bin: %d, %d, dst: %f ", frame, b, dst[(size_t)b]);
        }
        fftwf_execute(reversePlan);

        for (int i = 0; i < fftSize; ++i) {
          outSamples[(size_t)offset + i] = output[(size_t)i] / windowFFT[(size_t)i];
        }

    }


    fftwf_destroy_plan(plan);
    fftwf_destroy_plan(reversePlan);
    return;
}

inline STFTMag computeSTFT_FFTW(
    const std::vector<float>& samples,
    int sampleRate,
    int fftSize = 2048,
    int hopSize = 512
) {
  //printf("samples.size(): %d, fftSize: %d\n", (int)samples.size(), fftSize);
    if ((int)samples.size() < fftSize) throw std::runtime_error("audio too short for fftSize");

    STFTMag out;
    out.sampleRate = sampleRate;
    out.fftSize = fftSize;
    out.hopSize = hopSize;
    out.numBins = fftSize / 2 + 1;
    out.numFrames = ((int)samples.size() - fftSize) / hopSize + 1;
    out.mag.assign((size_t)out.numFrames * (size_t)out.numBins, 0.0f);

    auto windowFFT = makeHann(fftSize);

    std::vector<float> in((size_t)fftSize);
    std::vector<fftwf_complex> spec((size_t)out.numBins);

    fftwf_plan plan = fftwf_plan_dft_r2c_1d(
        fftSize, in.data(), spec.data(), FFTW_MEASURE
    );

    //printf("numbins: %d, numFrames: %d\n", out.numBins, out.numFrames);
    float maxBin = 0.0f;
    float maxVal = -9999999.0f;
    bool search = true;
    bool up = false;
    for (int frame = 0; frame < out.numFrames; ++frame) {
        int offset = frame * hopSize;

        for (int i = 0; i < fftSize; ++i) {
          in[(size_t)i] = samples[(size_t)offset + (size_t)i] * windowFFT[(size_t)i];
          //printf("%f\n", in[(size_t)i]);
        }

        fftwf_execute(plan);

        float* dst = out.mag.data() + (size_t)frame * (size_t)out.numBins;
        for (int b = 0; b < out.numBins; ++b) {
            float re = spec[(size_t)b][0];
            float im = spec[(size_t)b][1];
            dst[(size_t)b] = sqrtf(re * re + im * im);
            //printf("frame, bin: %d, %d, dst: %f ", frame, b, dst[(size_t)b]);
            if (search && dst[(size_t)b] > maxVal) {
              //printf("newTopBin: %f\n", ((float)sampleRate * (float)b) / (float)audioBufferSize);
              //printf("newTopBin: %d\n", b);
              maxBin = (float)b;
              maxVal = dst[(size_t)b];
              up = true;
            } else {
              if (up) {
                maxBin += -1 * (dst[(int)maxBin - 1] / dst[(int)maxBin]) / 2 + (dst[(int)maxBin + 1] / dst[(int)maxBin]) / 2;
                //printf("newPeak: %f\n", maxBin);
                /*
                if (std::abs(lastPeak) >= 1e-6) {
                  if (std::abs((maxBin / 2) - lastPeak) < 2) {
                    maxBin = lastPeak;
                    search = false;
                  }
                }
                if (maxBin > (fftSize * 50) / (float)sampleRate)
                  lastPeak = maxBin;*/
                up = false;
              }
            }
        }
    }
    out.highBin = maxBin;

    fftwf_destroy_plan(plan);
    return out;
}

inline void magToDbInPlace(STFTMag& stft, float floorDb = -80.0f)
{
    for (float& v : stft.mag) {
        float db = 20.0f * log10f(v + 1e-9f);
        if (db < floorDb) db = floorDb;
        v = db;
    }
}

inline void normalize01InPlace(std::vector<float>& a)
{
    float mn = 1e30f, mx = -1e30f;
    for (float v : a) { mn = std::min(mn, v); mx = std::max(mx, v); }
    float range = (mx - mn);
    if (range < 1e-12f) range = 1.0f;
    for (float& v : a) v = (v - mn) / range;
}

struct LogSpec {
    int width = 0;   // time columns (frames or downsampled)
    int height = 0;  // log rows
    std::vector<float> v; // [y*width + x] in [0,1]
};

// helper
inline float binHz(int bin, int sampleRate, int fftSize)
{
    return (float)bin * (float)sampleRate / (float)fftSize;
}

inline LogSpec remapToLogFreq(
    const STFTMag& stft,
    int rows = 512,
    float fMin = 20.0f,
    float fMax = 20000.0f
) {
    LogSpec out;
    out.width  = stft.numFrames;
    out.height = rows;
    out.v.assign((size_t)out.width * (size_t)out.height, 0.0f);

    // Precompute bin edges for each log row:
    // row r covers [f0,f1) where f is exponentially spaced.
    std::vector<int> binLo((size_t)rows), binHi((size_t)rows);

    const float logMin = logf(fMin);
    const float logMax = logf(fMax);

    for (int r = 0; r < rows; ++r) {
        float t0 = (float)r / (float)rows;
        float t1 = (float)(r + 1) / (float)rows;
        float f0 = expf(logMin + (logMax - logMin) * t0);
        float f1 = expf(logMin + (logMax - logMin) * t1);

        int lo = (int)floorf(f0 * stft.fftSize / stft.sampleRate);
        int hi = (int)ceilf (f1 * stft.fftSize / stft.sampleRate);

        lo = std::max(lo, 0);
        hi = std::min(hi, stft.numBins - 1);
        if (hi <= lo) hi = std::min(lo + 1, stft.numBins - 1);

        binLo[(size_t)r] = lo;
        binHi[(size_t)r] = hi;
    }

    // Average magnitude in each band
    for (int x = 0; x < stft.numFrames; ++x) {
        const float* frame = stft.mag.data() + (size_t)x * (size_t)stft.numBins;

        for (int r = 0; r < rows; ++r) {
            int lo = binLo[(size_t)r];
            int hi = binHi[(size_t)r];

            double sum = 0.0;
            int count = 0;
            for (int b = lo; b <= hi; ++b) { sum += frame[(size_t)b]; count++; }

            // IMPORTANT: If you want low freq at bottom, flip r in storage or shader.
            out.v[(size_t)r * (size_t)out.width + (size_t)x] = (float)(sum / std::max(1, count));
        }
    }

    // normalize to 0..1 (assumes input is already dB-ish)
    normalize01InPlace(out.v);
    return out;
}

inline LogSpec downsampleTimeMax(const LogSpec& in, int targetWidth)
{
    if (targetWidth >= in.width) return in;

    LogSpec out;
    out.width  = targetWidth;
    out.height = in.height;
    out.v.assign((size_t)out.width * (size_t)out.height, 0.0f);

    for (int y = 0; y < in.height; ++y) {
        for (int x = 0; x < targetWidth; ++x) {
            int x0 = (int)((int64_t)x     * in.width / targetWidth);
            int x1 = (int)((int64_t)(x+1) * in.width / targetWidth);
            if (x1 <= x0) x1 = x0 + 1;

            float m = 0.0f;
            for (int xi = x0; xi < x1; ++xi) {
                m = std::max(m, in.v[(size_t)y * (size_t)in.width + (size_t)xi]);
            }
            out.v[(size_t)y * (size_t)out.width + (size_t)x] = m;
        }
    }
    return out;
}

struct GrayImage {
    int w=0, h=0;
    std::vector<uint8_t> px; // size w*h
};

inline GrayImage toR8(const LogSpec& spec, bool flipY = true)
{
    GrayImage img;
    img.w = spec.width;
    img.h = spec.height;
    img.px.resize((size_t)img.w * (size_t)img.h);

    for (int y = 0; y < img.h; ++y) {
        int sy = flipY ? (img.h - 1 - y) : y; // flip so low freq is bottom if desired
        for (int x = 0; x < img.w; ++x) {
            float v = spec.v[(size_t)sy * (size_t)img.w + (size_t)x];
            int iv = (int)lrintf(v * 255.0f);
            iv = std::min(255, std::max(0, iv));
            img.px[(size_t)y * (size_t)img.w + (size_t)x] = (uint8_t)iv;
        }
    }
    return img;
}

inline GrayImage buildSpectrogramTextureR8(
    const std::string& wavPath,
    int fftSize = 2048,
    int hopSize = 512,
    int logRows = 512,
    int targetWidth = 4096,
    float floorDb = -80.0f,
    float fMin = 20.0f,
    float fMax = 20000.0f
) {
    AudioData a = loadWavMono(wavPath);

    STFTMag stft = computeSTFT_FFTW(a.mono, a.sampleRate, fftSize, hopSize);
    magToDbInPlace(stft, floorDb);

    // note: remapToLogFreq expects stft.mag in “some scale”; dB works best.
    LogSpec logSpec = remapToLogFreq(stft, logRows, fMin, fMax);
    LogSpec ds = downsampleTimeMax(logSpec, targetWidth);

    return toR8(ds, /*flipY=*/true);
}


float perfectIntervals[] = {
    1.0,
    3.0 / 2.0, // Fifth
    4.0 / 3.0, // Fourth
    5.0 / 4.0, // Major third
    6.0 / 5.0, // Minor third
    7.0 / 6.0, // Major second
    8.0 / 7.0,
    9.0 / 8.0,
    16.0 / 15.0, // Diatonic semitone
    7.0 / 5.0, // Tritone
    // Inversions
    8.0 / 5.0,
    10.0 / 6.0,
    12.0 /  7.0,
    7.0 / 4.0,
    16.0 / 9.0,
    15.0 / 8.0,
    10.0 / 7.0
};

Ratio perfectIntervalRatios[] {
  {1, 1},
  {3, 2},
  {5, 4},
  {7, 4},
  {9, 8},
  {11, 8},
  {13, 8},
  {15, 8},
  {17, 16},
  {19, 16},
  {21, 16},
  {23, 16},
  {25, 16},
  {27, 16},
  {29, 16},
  {31, 16},
  {4, 3},
  {5, 3},
  {6, 5},
  {7, 5},
  {8, 5},
  {9, 5},
  {7, 6},
  {9, 6},
  {11, 6},
  {8, 7},
  {9, 7},
  {10, 7},
  {11, 7},
  {12, 7},
  {13, 7}
};

float playhead_time = 0.0f;      // follows playback; playing starts from here
float loop_start_time = 0.0f;    // where a loop goes back to: the last place p put the playhead
float loop_end = -1.0f;
bool play_triggered_from_space = false;
bool seek_triggered = false;     // the playhead was moved by hand
bool loop_changed = false;       // the loop end was moved by hand
bool tuner_triggered = false;

template<typename Stream>
static void writeVarLen(Stream& f, uint32_t value) {
    uint8_t buf[5];
    int pos = 0;
    buf[pos++] = value & 0x7F;
    while ((value >>= 7))
        buf[pos++] = 0x80 | (value & 0x7F);
    for (int i = pos - 1; i >= 0; --i)
        f.put(buf[i]);
}

// What the note window shows, saved with the project: where it's scrolled
// to and its zoom, and how notes snap in pitch (h, '-', the scale's 1)
struct ViewState {
    float x0 = 0.0f, y0 = 6.0f;      // world x at the left edge, y at the top
    float sx = 120.0f, sy = 80.0f;   // pixels per beat, per octave
    int32_t harmMode = 0;            // Canvas2D::HarmMode
    Ratio scaleRoot{1, 1};
    bool scaleMinor = false;
    bool inverseHarmony = false;
};

// --- Write binary song file ---
bool save_song(const std::string& path,
               EventTree& beatEvents,
               const std::vector<Track>& tracks,
               const std::vector<std::vector<Clip>>& clips,
               const std::vector<std::vector<AutoLane>>& automation,
               const ViewState& view,
               const anim::Scene& scene)
{
    std::ofstream f(path, std::ios::binary);
    if (!f.is_open()) return false;

    // Magic header
    f.write("SONN", 4);

    float v;
    int t, l, p;
    uint32_t id, numB, denB, numR, denR;
    uint32_t eventCount = 0;

    // No time events: this section is kept so the layout stays the same,
    // and the tempo is in the GLOB section now.
    f.write(reinterpret_cast<const char*>(&eventCount), sizeof(eventCount));

    // Write number of beat events followed by beat Events in order

    Event* current = beatEvents.get_first();
    eventCount = 0;
    while (current) {
      eventCount++;
      current = next(current);
    }

    f.write(reinterpret_cast<const char*>(&eventCount), sizeof(eventCount));

    current = beatEvents.get_first();

    while (current) {
      v = current->beat;
      const std::string& expr = current->string_expr;
      l = (int)expr.size();
      t = current->type;
      p = current->profile;
      id = current->id;
      numB = current->num;
      denB = current->den;
      numR = current->ratio.num;
      denR = current->ratio.den;
      f.write(reinterpret_cast<const char*>(&v), sizeof(float));
      f.write(reinterpret_cast<const char*>(&l), sizeof(int));
      f.write(expr.data(), l);
      f.write(reinterpret_cast<const char*>(&t), sizeof(int));
      f.write(reinterpret_cast<const char*>(&id), sizeof(uint32_t));
      f.write(reinterpret_cast<const char*>(&numR), sizeof(uint32_t));
      f.write(reinterpret_cast<const char*>(&denR), sizeof(uint32_t));
      f.write(reinterpret_cast<const char*>(&numB), sizeof(uint32_t));
      f.write(reinterpret_cast<const char*>(&denB), sizeof(uint32_t));
      f.write(reinterpret_cast<const char*>(&p), sizeof(int));
      current = next(current);
    }

    uint32_t profileCount = (uint32_t)tracks.size();
    f.write(reinterpret_cast<char*>(&profileCount), sizeof(profileCount));
    for (const Track& tr : tracks) {
        for (int j = 0; j < 3; j++) {
            const OSCSettings& osc = tr.profile.settings[j];

            // Write enum as fixed-width integer
            int32_t wave = static_cast<int32_t>(osc.waveType);
            f.write(reinterpret_cast<char*>(&wave), sizeof(wave));

            f.write(reinterpret_cast<const char*>(&osc.attack),  sizeof(float));
            f.write(reinterpret_cast<const char*>(&osc.decay),   sizeof(float));
            f.write(reinterpret_cast<const char*>(&osc.sustain), sizeof(float));
            f.write(reinterpret_cast<const char*>(&osc.release), sizeof(float));
            f.write(reinterpret_cast<const char*>(&osc.gain),    sizeof(float));
        }
    }

    // Pd patch per track. Appended as its own tagged section so older
    // files (without it) still load, and older builds ignore it.
    f.write("PDPT", 4);
    for (const Track& tr : tracks) {
        uint32_t len = (uint32_t)tr.pdPatch.size();
        f.write(reinterpret_cast<const char*>(&len), sizeof(len));
        f.write(tr.pdPatch.data(), len);
    }
    // Gain per track, in dB
    f.write("PDGN", 4);
    for (const Track& tr : tracks)
        f.write(reinterpret_cast<const char*>(&tr.gainDb), sizeof(float));

    // Everything else about each track
    f.write("TRKS", 4);
    for (const Track& tr : tracks) {
        int32_t type = static_cast<int32_t>(tr.type);
        f.write(reinterpret_cast<const char*>(&type), sizeof(type));
        uint32_t len = (uint32_t)tr.name.size();
        f.write(reinterpret_cast<const char*>(&len), sizeof(len));
        f.write(tr.name.data(), len);
        f.write(reinterpret_cast<const char*>(&tr.color.r), sizeof(float));
        f.write(reinterpret_cast<const char*>(&tr.color.g), sizeof(float));
        f.write(reinterpret_cast<const char*>(&tr.color.b), sizeof(float));
        uint8_t flags[3] = {tr.mute, tr.solo, tr.armed};
        f.write(reinterpret_cast<const char*>(flags), sizeof flags);
        for (int j = 0; j < 3; j++) {
            f.write(reinterpret_cast<const char*>(&tr.profile.settings[j].freq), sizeof(float));
            f.write(reinterpret_cast<const char*>(&tr.profile.settings[j].hold), sizeof(float));
        }
    }

    // Audio clips per track: the file each was recorded to and where it
    // starts playing. Their positions are the EV_AUDIO_* events above.
    f.write("CLIP", 4);
    for (size_t i = 0; i < tracks.size(); i++) {
        uint32_t count = i < clips.size() ? (uint32_t)clips[i].size() : 0;
        f.write(reinterpret_cast<const char*>(&count), sizeof(count));
        for (uint32_t k = 0; k < count; k++) {
            const Clip& c = clips[i][k];
            uint32_t len = (uint32_t)c.file.size();
            f.write(reinterpret_cast<const char*>(&len), sizeof(len));
            f.write(c.file.data(), len);
            f.write(reinterpret_cast<const char*>(&c.startSample), sizeof(c.startSample));
        }
    }

    // VST3 plugins per track: names, tuning mode and settings
    auto putBytes = [&f](const void* data, uint32_t len) {
        f.write(reinterpret_cast<const char*>(&len), sizeof(len));
        f.write(reinterpret_cast<const char*>(data), len);
    };
    f.write("VST3", 4);
    for (const Track& tr : tracks) {
        putBytes(tr.vstInstrument.data(), (uint32_t)tr.vstInstrument.size());
        putBytes(tr.vstEffects.data(), (uint32_t)tr.vstEffects.size());
        int32_t tuning = tr.tuning;
        f.write(reinterpret_cast<const char*>(&tuning), sizeof(tuning));
        putBytes(tr.instrumentState.data(), (uint32_t)tr.instrumentState.size());
        uint32_t nfx = (uint32_t)tr.effectStates.size();
        f.write(reinterpret_cast<const char*>(&nfx), sizeof(nfx));
        for (const auto& st : tr.effectStates) putBytes(st.data(), (uint32_t)st.size());
    }

    // Reference frequency (the 1/1), in Hz
    f.write("REFF", 4);
    f.write(reinterpret_cast<const char*>(&ref), sizeof(float));

    // Gain of each beat event in dB (only notes use it), in the order the
    // beat events were written above
    f.write("NGDB", 4);
    f.write(reinterpret_cast<const char*>(&eventCount), sizeof(eventCount));
    for (current = beatEvents.get_first(); current; current = next(current))
      f.write(reinterpret_cast<const char*>(&current->gainDb), sizeof(float));

    // Automation per track: the lane automation mode shows, then every lane
    // with its points
    f.write("AUTO", 4);
    for (size_t i = 0; i < tracks.size(); i++) {
        const Track& tr = tracks[i];
        int32_t sel = tr.autoPlugin;
        f.write(reinterpret_cast<const char*>(&sel), sizeof(sel));
        f.write(reinterpret_cast<const char*>(&tr.autoParam), sizeof(tr.autoParam));
        putBytes(tr.autoName.data(), (uint32_t)tr.autoName.size());
        uint32_t lanes = i < automation.size() ? (uint32_t)automation[i].size() : 0;
        f.write(reinterpret_cast<const char*>(&lanes), sizeof(lanes));
        for (uint32_t k = 0; k < lanes; k++) {
            const AutoLane& lane = automation[i][k];
            int32_t plugin = lane.plugin;
            f.write(reinterpret_cast<const char*>(&plugin), sizeof(plugin));
            f.write(reinterpret_cast<const char*>(&lane.param), sizeof(lane.param));
            putBytes(lane.name.data(), (uint32_t)lane.name.size());
            uint32_t n = (uint32_t)lane.points.size();
            f.write(reinterpret_cast<const char*>(&n), sizeof(n));
            for (const AutoPoint& pt : lane.points) {
                f.write(reinterpret_cast<const char*>(&pt.beat), sizeof(float));
                f.write(reinterpret_cast<const char*>(&pt.value), sizeof(float));
            }
        }
    }

    // The base tempo, then the global lanes (see GlobalLane)
    f.write("GLOB", 4);
    f.write(reinterpret_cast<const char*>(&g_baseBpm), sizeof(float));
    uint32_t globalLanes = GLOBAL_LANES;
    f.write(reinterpret_cast<const char*>(&globalLanes), sizeof(globalLanes));
    for (const AutoLane& lane : g_globalLanes) {
        uint32_t n = (uint32_t)lane.points.size();
        f.write(reinterpret_cast<const char*>(&n), sizeof(n));
        for (const AutoPoint& pt : lane.points) {
            f.write(reinterpret_cast<const char*>(&pt.beat), sizeof(float));
            f.write(reinterpret_cast<const char*>(&pt.value), sizeof(float));
        }
    }

    // Each beat event's word (only note starts have them), in the order the
    // beat events were written above. Last, since older builds stop at a
    // chunk they don't know.
    f.write("WORD", 4);
    f.write(reinterpret_cast<const char*>(&eventCount), sizeof(eventCount));
    for (current = beatEvents.get_first(); current; current = next(current))
      putBytes(current->word.data(), (uint32_t)current->word.size());

    // The view, last for the same reason. Its size comes first, so fields
    // can be added at the end and older readers skip what they don't know.
    {
        std::string v;
        auto put = [&v](const auto& x) { v.append(reinterpret_cast<const char*>(&x), sizeof x); };
        put(view.x0); put(view.y0); put(view.sx); put(view.sy);
        put(view.harmMode);
        put(view.scaleRoot.num); put(view.scaleRoot.den);
        const uint8_t flags = (view.scaleMinor ? 1 : 0) | (view.inverseHarmony ? 2 : 0);
        put(flags);
        f.write("VIEW", 4);
        putBytes(v.data(), (uint32_t)v.size());
    }

    // The animation, as text (see anim::serialize). Last, after VIEW.
    {
        const std::string a = anim::serialize(scene);
        f.write("ANIM", 4);
        putBytes(a.data(), (uint32_t)a.size());
    }

    f.close();
    return true;
}

// Reads a clip's audio from its .wav, as mono at `sampleRate` (linear
// resampling if the file has another rate). Empty if the file can't be read.
static std::vector<float> loadClipAudio(const std::string& path, float sampleRate) {
    AudioData a;
    try { a = loadWavMono(path); } catch (const std::exception&) { return {}; }
    if (a.sampleRate <= 0 || std::abs(a.sampleRate - sampleRate) < 0.5f) return a.mono;
    double ratio = (double)a.sampleRate / sampleRate;
    std::vector<float> out((size_t)(a.mono.size() / ratio));
    for (size_t i = 0; i < out.size(); i++) {
        double src = i * ratio;
        size_t i0 = (size_t)src;
        size_t i1 = std::min(i0 + 1, a.mono.size() - 1);
        float t = (float)(src - i0);
        out[i] = a.mono[i0] * (1 - t) + a.mono[i1] * t;
    }
    return out;
}

float parseDivisor(char* n) {
    float numerator = 0;
    float denominator = 0;
    int s = 0;
    bool found = true;
    while (n[s] != '/') {
        if (s == (int)strlen(n) - 1) {
            found = false;
            s++;
            break;
        }
        s++;
    }
    int i = s - 1;
    int power = 0;
    while (i >= 0) {
        numerator += ((uint8_t)n[i] - 48) * std::pow(10, power);
        power++;
        i--;
    }
    if (found) {
        power = 0;
        int j = strlen(n) - 1;
        while (j > s) {
            denominator += ((uint8_t)n[j] - 48) * std::pow(10, power);
            j--;
            power++;
        }
        printf("res: %f\n", numerator / denominator);
        std::fflush(stdout);
        return numerator / denominator;
    } else {
        return numerator;
    }
}

char buttonLabels[36][32] = {"Export WAV",
    "BPM:          ",
    "Attack:          ",
    "Decay:          ",
    "Gain:            ",
    "Wav name:",
    "Jump size:",
    "Split size:",
    "Export MIDI",
    "Save project",
    "Load project",
    "Change wave",
    "Sustain:          ",
    "Release:          ",
    "OSC1: Sine",
    "OSC2: Sine",
    "Attack:          ",
    "Decay:          ",
    "Sustain:          ",
    "Release:          ",
    "Gain:              ",
    "OSC3: Sine",
    "Attack:          ",
    "Decay:          ",
    "Sustain:          ",
    "Release:          ",
    "Gain:              ",
    "Ref. Freq.:",
    "Hold:            ",
    "Freq:         ",
    "Hold:            ",
    "Freq:       ",
    "Hold:            ",
    "Freq:       ",
    "Harm. Range: ",
    "Alt. H. Range: "
    };
char texts[9][32] = {"file.wav", "              ", "              ", "440", "30", "30", "30", "2", "3"};
char originText[64];
char measureText[64];

struct EditorSettings {
    std::string wavName      = "file.wav";
    std::string jump;
    std::string split;
    std::string refFreq      = "440";
    std::string harmRange    = "2";
    std::string altHarmRange = "3";
};
EditorSettings g_settings;

struct Canvas2D {
    // World-space units
    // x = beats, y = octaves (increasing upward)
    float x0 = 0.0f;       // world x at left edge
    float y0 = 6.0f;       // world y at TOP edge (e.g., show around 6 octaves)
    float sx = 120.0f;     // pixels per beat
    float sy = 80.0f;      // pixels per octave

    bool  snap_to_grid = false;
    bool snap_harmonics = true;
    // h cycles how notes snap in pitch: to the harmonics of the focus, to
    // the harmonics of the root of the notes sounding together, or to a
    // scale across the whole window
    enum HarmMode { HARM_FOCI, HARM_CHORD, HARM_SCALE };
    HarmMode harmMode = HARM_FOCI;
    // Scale mode: the scale's 1, set by right-clicking a note (back to 1/1
    // on every h), and major or minor ('-')
    Ratio scaleRoot{1, 1};
    bool scaleMinor = false;
    float snap_x = 0.125f;  // snap to quarter-beats
    float snap_y = 1.0/12.0;  // snap to semitones

    EventTree beatEvents;

    bool placing = false;
    Vec2 anchorW{0,0};
    Ratio anchorR{0,0};
    Event* anchor = (Event*)malloc(sizeof(Event));
    float anchorBeat = 0.0f;
    char anchorExpr[20];
    std::vector<uint32_t> spareIDs;
    uint32_t nextID = 1;
    float split_start = -1.0f;
    std::string notice;   // a message for the status line, picked up (and cleared) by the main loop
    int heldProfile = -1;   // track of a note picked up with f / l, -1 = none
    float heldGainDb = 0.0f; // and its gain
    std::string heldWord;    // and its word

    std::vector<Event*> currentEvsAtCursor;

    Vec2 currently_dragged = {0.0f, 0.0f};
    bool dragging = false;
    Event* originEv = nullptr;

    Vec2 hoverW{0,0};
    Ratio hoverR{1,1};
    Vec2 unsnappedHoverW{0,0};
    float anchorBeatExact = 0.0f;

    // An end of an interval measured with e: a note, or a point on a
    // harmonic line (the line runs from t0 to t1, in seconds)
    struct MeasurePoint {
      Event* note = nullptr;
      bool harmonic = false;
      Ratio ratio{0, 0};
      float time = 0.0f;        // where the point was picked
      float t0 = 0.0f, t1 = 0.0f;
      bool valid() const { return note || harmonic; }
      Ratio r() const { return note ? note->ratio : ratio; }
      float x() const { return note ? note->time : time; }
    };
    MeasurePoint select1, select2;
    bool selectFirst = true;
    char compareText[64];

    // '-': the focus harmonics go down from the focus (8/9, 4/5, ...)
    // instead of up (9/8, 5/4, ...)
    bool inverseHarmony = false;

    // The view saved with the project
    ViewState viewState() const {
      ViewState v;
      v.x0 = x0; v.y0 = y0; v.sx = sx; v.sy = sy;
      v.harmMode = harmMode;
      v.scaleRoot = scaleRoot;
      v.scaleMinor = scaleMinor;
      v.inverseHarmony = inverseHarmony;
      return v;
    }
    // Takes what makes sense of a loaded view and leaves the rest
    void applyViewState(const ViewState& v) {
      auto ok = [](float f) { return std::isfinite(f); };
      if (ok(v.x0)) x0 = v.x0;
      if (ok(v.y0)) y0 = v.y0;
      if (ok(v.sx) && v.sx > 0.0f) sx = std::clamp(v.sx, 2.0f, 20000.0f);
      if (ok(v.sy) && v.sy > 0.0f) sy = std::clamp(v.sy, 2.0f, 20000.0f);
      if (v.harmMode >= HARM_FOCI && v.harmMode <= HARM_SCALE) harmMode = (HarmMode)v.harmMode;
      if (v.scaleRoot.num > 0 && v.scaleRoot.den > 0) scaleRoot = v.scaleRoot;
      scaleMinor = v.scaleMinor;
      inverseHarmony = v.inverseHarmony;
    }

    // Notes copied with c, pasted at the cursor with v. Kept by value, so
    // they survive the originals being edited or deleted.
    struct CopiedNote {
      float offset;   // beats after the earliest copied note
      float length;   // beats
      Ratio ratio;
      int profile;
      float gainDb;
      bool perc = false;   // a perc blip (no length or ratio)
      std::string word;
    };
    std::vector<CopiedNote> clipboard;

    // Note gain box (g): the dB value being typed, and the notes it goes to
    // on Enter. Esc cancels.
    struct GainEdit {
      bool active = false;
      std::string text;
      std::vector<Event*> targets;   // note starts
      int lane = -1;           // >= 0: typing a value for this global lane instead
      float beat = 0.0f;       // at this beat
    } gainEdit;

    // Word box (w): the word or syllable sung on a note. Enter sets it, Tab
    // sets it and moves on to the track's next note (Shift+Tab: the one
    // before), Esc cancels. An empty box removes the word.
    struct WordEdit {
      bool active = false;
      std::string text;
      Event* target = nullptr;   // note start
    } wordEdit;
    bool showWords = true;       // draw notes' words over them ("Show words" in the menu bar)

    void startWordEdit(Event* note) {
      if (!note || note->type != EV_NOTE_START) return;
      wordEdit = {true, note->word, note};
      SDL_StartTextInput();   // the text arrives as SDL_TEXTINPUT
    }

    // Printable ASCII only: the font has no other glyphs
    void wordEditText(const char* utf8) {
      for (const char* c = utf8; *c; c++)
        if (*c >= 32 && *c <= 126 && wordEdit.text.size() < 200) wordEdit.text.push_back(*c);
    }

    void wordEditBackspace() {
      std::string& t = wordEdit.text;
      while (t.size() > 1 && (t.back() & 0xC0) == 0x80) t.pop_back();   // a whole UTF-8 character
      if (!t.empty()) t.pop_back();
    }

    // Sets the word; step = +1 / -1 then opens the box on the next / previous
    // note of the same track
    void commitWordEdit(int step = 0) {
      Event* note = wordEdit.target;
      std::string w = wordEdit.text;
      wordEdit = {};
      if (!note || !hasEvent(note)) return;
      size_t a = w.find_first_not_of(' '), b = w.find_last_not_of(' ');
      w = a == std::string::npos ? "" : w.substr(a, b - a + 1);
      if (w != note->word) {
        pushUndo();
        note->word = w;
      }
      if (step == 0) return;
      std::vector<Event*> notes;   // the track's notes, in time order
      for (Event* e = beatEvents.get_first(); e; e = next(e))
        if (e->type == EV_NOTE_START && e->profile == note->profile) notes.push_back(e);
      auto it = std::find(notes.begin(), notes.end(), note);
      if (it == notes.end()) return;
      if (step > 0 && it + 1 != notes.end()) startWordEdit(*(it + 1));
      if (step < 0 && it != notes.begin()) startWordEdit(*(it - 1));
    }

    // The EV_NOTE_END that closes a note start, or nullptr
    static Event* noteEndOf(Event* start) {
      Event* e = start ? next(start) : nullptr;
      while (e && !(e->type == EV_NOTE_END && e->id == start->id)) e = next(e);
      return e;
    }

    std::vector<Event*> selectedNotes() {
      std::vector<Event*> out;
      for (Event* e = beatEvents.get_first(); e; e = next(e))
        if (e->type == EV_NOTE_START && e->selected) out.push_back(e);
      return out;
    }

    std::vector<Event*> selectedBlips() {
      std::vector<Event*> out;
      for (Event* e = beatEvents.get_first(); e; e = next(e))
        if (e->type == EV_PERC && e->selected) out.push_back(e);
      return out;
    }

    // Selected notes and blips together, for the keys that act on both
    std::vector<Event*> selectedEvents() {
      std::vector<Event*> out = selectedNotes();
      for (Event* b : selectedBlips()) out.push_back(b);
      return out;
    }

    // Deselects every note and blip. Returns true if any was selected.
    bool clearSelection() {
      bool any = false;
      for (Event* e = beatEvents.get_first(); e; e = next(e))
        if (e->selected) { e->selected = false; any = true; }
      if (!autoSel.beats.empty()) { autoSel.beats.clear(); any = true; }
      return any;
    }

    bool hasEvent(const Event* ev) {
      for (Event* e = beatEvents.get_first(); e; e = next(e))
        if (e == ev) return true;
      return false;
    }

    void copyNotes(const std::vector<Event*>& starts) {
      if (starts.empty()) return;
      clipboard.clear();
      float first = starts[0]->beat;
      for (Event* s : starts) first = std::min(first, s->beat);
      for (Event* s : starts) {
        if (s->type == EV_PERC) {
          clipboard.push_back({s->beat - first, 0.0f, s->ratio, s->profile, s->gainDb, true});
          continue;
        }
        Event* end = noteEndOf(s);
        if (!end) continue;
        clipboard.push_back({s->beat - first, end->beat - s->beat, s->ratio, s->profile, s->gainDb, false, s->word});
      }
    }

    // Puts the clipboard down with its earliest note at `beat`
    void pasteNotes(float beat) {
      for (const CopiedNote& n : clipboard) {
        if (n.perc) {
          // Same as placing a blip by clicking: its own id, so it can be
          // removed without touching other events at that beat
          deleteBlips(blipsAt(n.profile, beat + n.offset, {}));
          Event* ev = new Event(beat + n.offset, "4", EV_PERC);
          ev->profile = n.profile;
          ev->gainDb = n.gainDb;
          if (!spareIDs.empty()) { ev->id = spareIDs.back(); spareIDs.pop_back(); }
          else ev->id = nextID++;
          ev->time = calc_time(ev->beat);
          beatEvents.insert(ev);
          continue;
        }
        Event* e1 = new Event(beat + n.offset, EV_NOTE_START, n.ratio);
        Event* e2 = new Event(beat + n.offset + n.length, EV_NOTE_END);
        e1->profile = e2->profile = n.profile;
        e1->gainDb = n.gainDb;
        e1->word = n.word;
        if (!spareIDs.empty()) {
          e1->id = e2->id = spareIDs.back();
          spareIDs.pop_back();
        } else {
          e1->id = e2->id = nextID++;
        }
        e1->time = calc_time(e1->beat);
        e2->time = calc_time(e2->beat);
        beatEvents.insert(e1);
        beatEvents.insert(e2);
      }
      if (!clipboard.empty()) empty = false;
    }

    // Box select: Shift + left-drag in the notes or the perc strip. Corners
    // in world space (seconds, octaves), so the box stays put while panning.
    // In the perc strip only the x (time) is used, and the box covers whole
    // lanes, from laneA to laneB.
    struct BoxSelect {
      bool active = false;
      Vec2 a{0, 0}, b{0, 0};
      bool perc = false;
      int laneA = 0, laneB = 0;
    } box;

    // Notes and blips picked up with m: they follow the cursor in time
    // (keeping their pitches, lanes and spacing) until a click puts them
    // down. Esc cancels.
    struct MoveSel {
      bool active = false;
      float anchorBeat = 0.0f;       // snapped beat the cursor was at on m
      std::vector<Event*> starts;    // note starts and blips
    } moveSel;
    float moveDelta = 0.0f;          // beats the picked-up events would move, this frame

    // Set after a click has been used up (e.g. putting moved notes down), so
    // holding the button doesn't then go on to start a note. Cleared on release.
    bool swallowClick = false;

    // Selects every note that overlaps the box (in time) and whose pitch is
    // inside it. Adds to the current selection.
    void selectInBox(Vec2 a, Vec2 b) {
      float t0 = std::min(a.x, b.x), t1 = std::max(a.x, b.x);
      float y0 = std::min(a.y, b.y), y1 = std::max(a.y, b.y);
      for (Event* e = beatEvents.get_first(); e; e = next(e)) {
        if (e->type != EV_NOTE_START) continue;
        Event* end = noteEndOf(e);
        float oct = ratio_to_octave(e->ratio);
        if (end && e->time <= t1 && end->time >= t0 && oct >= y0 && oct <= y1)
          e->selected = true;
      }
    }

    // A copy of e at another beat (a new event, so the audio thread can
    // finish walking the old one)
    Event* cloneEventAt(const Event* e, float beat) {
      Event* c = e->string_expr.empty() ? new Event(beat, e->type) : new Event(beat, e->string_expr, e->type);
      c->time = calc_time(beat);
      c->ratio = e->ratio;
      c->beatL = e->beatL; c->beatR = e->beatR;
      c->num = e->num; c->den = e->den;
      c->primeFactors = e->primeFactors;
      c->origin = e->origin;
      c->selected = e->selected;
      c->gainDb = e->gainDb;
      c->word = e->word;
      c->profile = e->profile;
      c->id = e->id;
      return c;
    }

    // Shifts notes (given by their starts) and blips by delta beats
    void moveNotes(const std::vector<Event*>& starts, float delta) {
      std::map<Event*, Event*> moved;   // old -> new
      for (Event* s : starts) {
        if (!hasEvent(s)) continue;
        if (s->type == EV_PERC) { moved[s] = cloneEventAt(s, s->beat + delta); continue; }
        Event* end = noteEndOf(s);
        if (!end) continue;
        moved[s] = cloneEventAt(s, s->beat + delta);
        moved[end] = cloneEventAt(end, end->beat + delta);
      }
      if (moved.empty()) return;
      // Blips that moved blips land on are replaced
      std::vector<Event*> moving;
      for (auto& [o, n] : moved) moving.push_back(o);
      std::vector<Event*> covered;
      for (auto& [o, n] : moved)
        if (o->type == EV_PERC)
          for (Event* c : blipsAt(o->profile, n->beat, moving))
            if (std::find(covered.begin(), covered.end(), c) == covered.end()) covered.push_back(c);
      deleteBlips(covered);
      std::vector<Event*> old;
      for (auto& [o, n] : moved) { beatEvents.remove_event(o); old.push_back(o); }
      for (auto& [o, n] : moved) beatEvents.insert(n);
      beatEvents.reparent_tree();
      beatEvents.ordered = false;
      // Keep links to the moved notes pointing at their new copies
      auto remap = [&](Event*& p) { auto it = p ? moved.find(p) : moved.end(); if (it != moved.end()) p = it->second; };
      for (Event* e = beatEvents.get_first(); e; e = next(e)) remap(e->origin);
      remap(select1.note);
      remap(select2.note);
      remap(originEv);
      forgetEvents(old);   // anything else (gain box, clip edit) lets go
    }

    // Removes the foci on `ratio`, as d does when deleting a note: a focus
    // following another focus becomes a break, otherwise it's removed.
    void removeFociOn(Ratio ratio) {
      std::vector<Event*> foci;
      for (Event* e = beatEvents.get_first(); e; e = next(e))
        if (e->type == EV_FOCUS) foci.push_back(e);
      Event* previous = nullptr;
      for (Event* f : foci) {
        if (f->ratio.num == ratio.num && f->ratio.den == ratio.den) {
          if (previous && !(previous->ratio.num == 0 && previous->ratio.den == 0)) {
            f->ratio = {0, 0};
          } else {
            beatEvents.remove_event(f);
            continue;
          }
        }
        previous = f;
      }
    }

    // Blips on `track` at `beat`, other than those in `keep`. A blip put
    // down (moved or pasted) replaces these, so a lane never has two at
    // one beat (which would trigger it twice).
    std::vector<Event*> blipsAt(int track, float beat, const std::vector<Event*>& keep) {
      std::vector<Event*> out;
      for (Event* e = beatEvents.get_first(); e; e = next(e))
        if (e->type == EV_PERC && e->profile == track && std::abs(e->beat - beat) < 1e-4f &&
            std::find(keep.begin(), keep.end(), e) == keep.end())
          out.push_back(e);
      return out;
    }

    void deleteBlips(const std::vector<Event*>& blips) {
      std::vector<Event*> removed;
      for (Event* b : blips) {
        if (!hasEvent(b)) continue;
        beatEvents.remove_event(b);
        removed.push_back(b);
      }
      beatEvents.ordered = false;
      forgetEvents(removed);
      if (moveSel.active) {
        auto& v = moveSel.starts;
        v.erase(std::remove_if(v.begin(), v.end(), [&](Event* e) { return !hasEvent(e); }), v.end());
        if (v.empty()) moveSel = {};
      }
    }

    // Deletes notes (given by their starts), with their foci
    void deleteNotes(const std::vector<Event*>& starts) {
      std::vector<Event*> removed;
      for (Event* s : starts) {
        if (!hasEvent(s)) continue;
        Event* end = noteEndOf(s);
        removeFociOn(s->ratio);
        beatEvents.remove_event(s);
        removed.push_back(s);
        if (end) { beatEvents.remove_event(end); removed.push_back(end); }
      }
      beatEvents.ordered = false;
      forgetEvents(removed);
      if (moveSel.active) {
        auto& v = moveSel.starts;
        v.erase(std::remove_if(v.begin(), v.end(), [&](Event* e) { return !hasEvent(e); }), v.end());
        if (v.empty()) moveSel = {};
      }
    }

    void startGainEdit(std::vector<Event*> targets) {
      if (targets.empty()) return;
      gainEdit = {true, "", std::move(targets)};
    }

    void cancelGainEdit() { gainEdit = {}; }

    // A key typed while the gain box is open: digits, '.', '-', '+',
    // Backspace, and Enter to apply.
    void gainEditKey(int key) {
      std::string& t = gainEdit.text;
      if (key == '\r' || key == '\n') {
        commitGainEdit();
      } else if (key == 8 || key == 127) {
        if (!t.empty()) t.pop_back();
      } else if (((key >= '0' && key <= '9') || key == '.' || key == '-' || key == '+') && t.size() < 12) {
        t.push_back((char)key);
      }
    }

    // Puts a point at the typed value: BPM or dB depending on the lane
    void commitLaneValue() {
      const GainEdit ed = gainEdit;
      gainEdit = {};
      char* end = nullptr;
      float x = std::strtof(ed.text.c_str(), &end);
      if (ed.text.empty() || !end || *end != '\0' || !std::isfinite(x)) return;
      float value = ed.lane == GLOBAL_TEMPO ? valueFromTempo(std::clamp(x, TEMPO_MIN, TEMPO_MAX))
                                            : valueFromMasterDb(std::clamp(x, MASTER_MIN_DB, 0.0f));
      {
        std::lock_guard<std::mutex> lock(g_automationMutex);
        putAutoPoint(g_globalLanes[ed.lane].points, ed.beat, value);
      }
      if (ed.lane == GLOBAL_TEMPO) applyTempo();
    }

    void commitGainEdit() {
      if (gainEdit.lane >= 0) { commitLaneValue(); return; }
      char* end = nullptr;
      float db = std::strtof(gainEdit.text.c_str(), &end);
      if (!gainEdit.text.empty() && end && *end == '\0' && std::isfinite(db)) {
        db = std::clamp(db, PdHost::MIN_DB, 24.0f);
        pushUndo();
        for (Event* e : gainEdit.targets)
          if (hasEvent(e)) e->gainDb = db;   // skip notes deleted meanwhile
      }
      gainEdit = {};
    }

    // Drops every pointer to a note, for when the whole song is replaced
    void forgetNotes() {
      select1 = select2 = {};
      selectFirst = true;
      originEv = nullptr;
      gainEdit = {};
      wordEdit = {};
    }

    // ---- Undo / redo ----
    // Each step is a copy of beatEvents (notes, foci, splits, perc blips and
    // clip extents) taken just before an edit, plus each clip's start
    // offset. Tempo, tracks, automation and selection-only changes aren't
    // steps. Track deletes / reorders and loading clear the history, since
    // they renumber the tracks the copies refer to.
    struct EventSnap {
      float beat, time;
      std::string expr;
      Ratio ratio;
      float beatL, beatR;
      uint32_t num, den;
      bool selected;
      float gainDb;
      int profile, type;
      uint32_t id;
      int origin;           // index of the origin note in the snapshot, -1 = none
      uint64_t clipStart;   // EV_AUDIO_START: its clip's startSample
      std::string word;
    };
    using Snapshot = std::vector<EventSnap>;
    static constexpr size_t UNDO_LIMIT = 5;
    std::deque<Snapshot> undoStack, redoStack;

    Snapshot snapshot() {
      std::vector<Event*> evs;
      std::map<const Event*, int> index;
      for (Event* e = beatEvents.get_first(); e; e = next(e)) {
        index[e] = (int)evs.size();
        evs.push_back(e);
      }
      Snapshot s;
      s.reserve(evs.size());
      for (Event* e : evs) {
        auto o = e->origin ? index.find(e->origin) : index.end();
        const Clip* c = e->type == EV_AUDIO_START ? clipOf(e) : nullptr;
        s.push_back({e->beat, e->time, e->string_expr, e->ratio, e->beatL, e->beatR,
                     e->num, e->den, e->selected, e->gainDb, e->profile, e->type, e->id,
                     o == index.end() ? -1 : o->second, c ? c->startSample : 0, e->word});
      }
      return s;
    }

    void restore(const Snapshot& s) {
      // Like load_song, the old events are dropped rather than freed: the
      // audio thread may still be walking them.
      beatEvents.root = nullptr;
      std::vector<Event*> made;
      made.reserve(s.size());
      uint32_t maxID = 0;
      for (const EventSnap& n : s) {
        Event* e = n.expr.empty() ? new Event(n.beat, n.type) : new Event(n.beat, n.expr, n.type);
        e->time = calc_time(n.beat);   // the tempo may have changed since
        e->ratio = n.ratio;
        e->beatL = n.beatL; e->beatR = n.beatR;
        e->num = n.num; e->den = n.den;
        if (n.den != 0) e->primeFactors = getPrimeFactors(n.den);
        e->selected = n.selected;
        e->gainDb = n.gainDb;
        e->word = n.word;
        e->profile = n.profile;
        e->id = n.id;
        if (n.type != EV_AUDIO_START && n.type != EV_AUDIO_END) maxID = std::max(maxID, n.id);
        if (n.type == EV_AUDIO_START)
          if (Clip* c = clipOf(e)) c->startSample = n.clipStart;
        beatEvents.insert(e);
        made.push_back(e);
      }
      for (size_t i = 0; i < s.size(); i++)
        if (s[i].origin >= 0) made[i]->origin = made[s[i].origin];
      beatEvents.reparent_tree();
      beatEvents.ordered = false;
      nextID = std::max(nextID, maxID + 1);
      if (!s.empty()) empty = false;

      // Nothing may point at the old events
      forgetNotes();
      clipEdit = {};
      moveSel = {};
      box = {};
      placing = dragging = false;
      heldProfile = -1;
    }

    // Call just before an edit to beatEvents
    void pushUndo() {
      undoStack.push_back(snapshot());
      while (undoStack.size() > UNDO_LIMIT) undoStack.pop_front();
      redoStack.clear();
    }

    void clearHistory() { undoStack.clear(); redoStack.clear(); }

    bool undo() { return stepHistory(undoStack, redoStack); }
    bool redo() { return stepHistory(redoStack, undoStack); }

    bool stepHistory(std::deque<Snapshot>& from, std::deque<Snapshot>& to) {
      if (from.empty()) return false;
      to.push_back(snapshot());
      while (to.size() > UNDO_LIMIT) to.pop_front();
      restore(from.back());
      from.pop_back();
      return true;
    }

    Event* createEvExpr(float v, std::string expr, int t) { return new Event(v, expr, t); }

    Event* createEv(float v, int t) { return new Event(v, t); }

    // Call after changing the tempo lane or the base tempo. The music stays
    // on its beats, so everything placed in seconds moves to match.
    void applyTempo() {
        const float head = calc_beat(playhead_time), loopStart = calc_beat(loop_start_time);
        const float loopEnd = loop_end < 0.0f ? -1.0f : calc_beat(loop_end);
        const float recordStart = calc_beat(recordStartTime);
        g_tempoMap.build(g_globalLanes[GLOBAL_TEMPO].points, g_baseBpm);
        for (Event* e = beatEvents.get_first(); e; e = next(e)) e->time = calc_time(e->beat);
        playhead_time = calc_time(head);
        loop_start_time = calc_time(loopStart);
        if (loopEnd >= 0.0f) loop_end = calc_time(loopEnd);
        recordStartTime = calc_time(recordStart);
        if (engine) engine->setTempoMap(g_tempoMap);
    }

    // The closest whole beat or rhythm split
    float snapToDivision(float beat) {
        float snapped = snap_beat(beatEvents.root, beat, 999999999.0f);
        if (std::abs(beat - std::round(beat)) < std::abs(beat - snapped)) snapped = std::round(beat);
        return snapped;
    }

    // p puts the playhead on a division; with Shift, exactly at the cursor
    void movePlayhead(float beat) {
        if (!(SDL_GetModState() & KMOD_SHIFT)) beat = snapToDivision(beat);
        playhead_time = loop_start_time = calc_time(std::max(0.0f, beat));
        seek_triggered = true;
    }

    void addCanvasRect(VulkanRenderer& renderer, Vec2 topLeft, Vec2 bottomRight, float rx, float ry, float rw, float rh, float r, float g, float b) {
        float x = rx;
        float y = ry;
        float w = rw;
        float h = rh;

        if (x + w < topLeft.x || x > bottomRight.x || y + h < bottomRight.y || y > topLeft.y) {
            return;
        }

        if (x < topLeft.x) {
            x = topLeft.x;
        }
        if (y < bottomRight.y) {
            y = bottomRight.y;
        }
        if (x + w > bottomRight.x) {
            w = std::abs(x  - bottomRight.x);
        } else if (std::abs(x - rx) > 1e-6) {
            w -= std::abs(x - rx);
        }
        if (y + h > topLeft.y) {
            h = std::abs(topLeft.y - y);
        } else if (std::abs(x - ry) > 1e-6) {
            h -= std::abs(y - ry);
        }
        if (w != 0 && h != 0) {
            renderer.addRect(x, y, w, h, r, g, b);
        }
    }

    void addCanvasPercBlip(VulkanRenderer& renderer, Vec2 topLeft, Vec2 bottomRight, float x, float y, float t, float l, float r, float g, float b) {
      float xp = x;
      float yp = y;

      if (x + l < topLeft.x || x > bottomRight.x || y + (t / 2) < bottomRight.y || y > topLeft.y)
        return;

      renderer.addPercBlip(xp, yp, t, l, r, g, b);
    }

    // Inserts divisions - 1 rhythm splits (EV_BEAT) evenly between beats a
    // and b. Each split stores its position within the beat as num/den, built
    // from the splits (if any) at the two ends, so nested splits get the
    // right notches.
    void insertSplit(float a, float b, int divisions) {
      if (divisions < 2 || std::abs(b - a) < 1e-6) return;
      float start = std::min(a, b), end = std::max(a, b);
      float inc = (end - start) / divisions;
      Event* ev1 = findBeatEv(beatEvents.root, start);   // splits at the ends
      Event* ev2 = findBeatEv(beatEvents.root, end);
      int offset = std::floor(end) - std::floor(start);
      int startNum = 0, startDen = 1, endNum = 0, endDen = 1;
      if (ev1) { startNum = ev1->num; startDen = ev1->den; }
      if (ev2) { endNum = ev2->num; endDen = ev2->den; }
      endNum += endDen * offset;
      int diffDen = std::lcm(startDen, endDen);
      int diffNum = (diffDen / endDen) * endNum - (diffDen / startDen) * startNum;
      // Splitting exactly one whole beat: draw like a plain subdivision
      bool wholeBeat = std::abs(std::floor(end) - end) < 1e-6 && std::abs(std::floor(start) - start) < 1e-6 &&
                       std::abs((end - start) - 1.0f) < 1e-6;

      // Counted, not accumulated, so float error can't add a split at `end`
      for (int n = 1; n < divisions; n++) {
        Event* toInsert = new Event(start + n * inc, EV_BEAT);
        toInsert->id = nextID++;   // unique, so it can be removed on its own
        toInsert->beatL = wholeBeat ? 0 : start;
        toInsert->beatR = wholeBeat ? 0 : end;
        int unsimpNum = diffNum * n;
        int unsimpDen = diffDen * divisions;
        int lcm = std::lcm(startDen, unsimpDen);
        unsimpNum = (lcm / unsimpDen) * unsimpNum + (lcm / startDen) * startNum;
        unsimpDen = lcm;
        while (unsimpNum - unsimpDen > 0)
          unsimpNum -= unsimpDen;
        int g = std::gcd(unsimpNum, unsimpDen);
        toInsert->num = g ? unsimpNum / g : unsimpNum;
        toInsert->den = g ? unsimpDen / g : unsimpDen;
        toInsert->primeFactors = getPrimeFactors(toInsert->den);
        toInsert->time = calc_time(toInsert->beat);
        beatEvents.insert(toInsert);
      }
    }

    // ---- Audio clips ----
    AudioEngine* engine = nullptr;   // for its sample rate, plugins and tempo

    // A clip on the timeline: its EV_AUDIO_START / EV_AUDIO_END pair
    struct ClipSpan { Event* start = nullptr; Event* end = nullptr; };

    std::vector<ClipSpan> clipSpans() {
      std::vector<ClipSpan> spans;
      for (Event* e = beatEvents.get_first(); e; e = next(e)) {
        if (e->type == EV_AUDIO_START) {
          spans.push_back({e, nullptr});
        } else if (e->type == EV_AUDIO_END) {
          for (ClipSpan& sp : spans)
            if (!sp.end && sp.start->profile == e->profile && sp.start->id == e->id) { sp.end = e; break; }
        }
      }
      spans.erase(std::remove_if(spans.begin(), spans.end(), [](const ClipSpan& sp) { return !sp.end; }),
                  spans.end());
      return spans;
    }

    static Clip* clipOf(const Event* e) {
      if (!e || e->profile < 0 || e->profile >= (int)g_clips.size()) return nullptr;
      auto& clips = g_clips[e->profile];
      return e->id < clips.size() ? &clips[e->id] : nullptr;
    }

    // A clip being trimmed (l) or moved (m); it follows the cursor until a
    // click commits it or Esc cancels.
    enum ClipEditMode { CLIP_NONE, CLIP_TRIM_START, CLIP_TRIM_END, CLIP_MOVE };
    struct ClipEdit {
      ClipEditMode mode = CLIP_NONE;
      ClipSpan span;
      float grab = 0.0f;   // move: cursor beat minus clip start beat when grabbed
    } clipEdit;

    // ---- Spectrogram overlay ----
    // o over a clip draws its spectrogram over the notes, stretched so its
    // time and pitch line up with the canvas's. One clip at a time: o over
    // the same clip, or anywhere off a clip, hides it.
    struct SpectroOverlay {
      int track = -1;                        // the clip, g_clips[track][clip]; -1 = none
      uint32_t clip = 0;
      std::unique_ptr<SpectrogramJob> job;   // while it's being computed
      PitchSpectrogram spec;                 // the texture's layout (pixels dropped)
      int tex = -1;                          // the renderer's texture; -1 = not uploaded
    } spectro;
    uint32_t maxTextureSize = 4096;          // the renderer's, set by the main loop
    std::vector<int> spectroTexToFree;       // the renderer frees these at the next poll

    void hideSpectrogram() {
      spectro.job.reset();   // cancels it if it's still going
      if (spectro.tex >= 0) spectroTexToFree.push_back(spectro.tex);
      spectro.tex = -1;
      spectro.spec = {};
      spectro.track = -1;
    }

    void toggleSpectrogram(const ClipSpan& sp) {
      const bool same = spectro.track == sp.start->profile && spectro.clip == sp.start->id;
      hideSpectrogram();
      if (same) return;
      showSpectrogram(sp);
    }

    void showSpectrogram(const ClipSpan& sp) {
      hideSpectrogram();
      if (!engine) return;
      std::vector<float> samples;
      std::string file;
      {
        std::lock_guard<std::mutex> lock(g_clipsMutex);
        const Clip* c = clipOf(sp.start);
        if (!c || c->samples.empty()) return;
        samples = c->samples;
        file = c->file;
      }
      spectro.track = sp.start->profile;
      spectro.clip = sp.start->id;
      spectro.job = std::make_unique<SpectrogramJob>(std::move(samples), engine->sampleRate,
                                                     (int)std::min<uint32_t>(maxTextureSize, 16384));
      notice = "Spectrogram of " + std::filesystem::path(file).filename().string() + ": computing...";
    }

    // ---- Live spectrogram ----
    // While recording, the input's spectrogram is drawn over the notes as it
    // comes in, from where recording started (each pass round a loop starts
    // again there). When the take is finished it hands over to the finished
    // clip's spectrogram, scaled to the clip and complete to its end.
    struct LiveSpectro {
      std::unique_ptr<LiveSpectrogram> an;
      int pass = -1;
      std::vector<int> tiles;      // the renderer's texture per tile (-1: none)
      int uploaded = 0;            // columns before this are final on the GPU
      bool handingOver = false;    // take finished: kept until the clip's spectrogram is up
      double startTime = 0.0;      // seconds: where the pass's first sample is heard
    } live;

    void endLiveSpectrogram() {
      for (int t : live.tiles)
        if (t >= 0) spectroTexToFree.push_back(t);
      live = {};
    }

    // Main loop, every pass while recording: analyses the new input of the
    // current pass (x: its samples from its first beat, heard at startTime)
    // and uploads it
    void updateLiveSpectrogram(VulkanRenderer& r, const float* x, size_t n, int pass, double startTime) {
      if (!engine) return;
      if (!live.an || live.pass != pass || live.handingOver) {
        endLiveSpectrogram();
        live.an = std::make_unique<LiveSpectrogram>(engine->sampleRate, (int)std::min<uint32_t>(maxTextureSize, 8192));
        live.pass = pass;
      }
      live.startTime = startTime;
      if (!x || n == 0) return;
      LiveSpectrogram& an = *live.an;
      an.advance(x, n);

      const int tw = an.tileWidth(), h = an.layout().height;
      const int c0 = live.uploaded, c1 = an.doneMax();
      for (int t = c0 / tw; c1 > c0 && t <= (c1 - 1) / tw; t++) {
        while ((int)live.tiles.size() <= t) live.tiles.push_back(-1);
        if (live.tiles[t] < 0) live.tiles[t] = r.createSpectrogram(tw, h);
        const uint8_t* px = an.tile(t);
        if (live.tiles[t] < 0 || !px) continue;   // out of textures: the rest isn't shown
        const int a = std::max(c0, t * tw), b = std::min(c1, (t + 1) * tw);
        r.updateSpectrogram(live.tiles[t], a - t * tw, b - a, px + (a - t * tw), (size_t)tw);
      }
      live.uploaded = an.doneMin();
      an.releaseBefore(live.uploaded);
    }

    // Main loop, while nothing is being recorded or finished: drops a live
    // spectrogram that has nothing to hand over to
    void idleLiveSpectrogram() {
      if (live.an && !live.handingOver) endLiveSpectrogram();
    }

    // Main loop, when a take has been turned into clips: shows the clip made
    // from `file` (the last pass), which replaces the live one once it's ready
    void finishLiveSpectrogram(const std::string& file) {
      if (!live.an) return;
      for (const ClipSpan& sp : clipSpans()) {
        const Clip* c = clipOf(sp.start);
        if (c && c->file == file) {
          showSpectrogram(sp);
          notice.clear();   // the status keeps saying what was recorded
          live.handingOver = true;
          return;
        }
      }
      endLiveSpectrogram();
    }

    // Main loop, every iteration: uploads a finished spectrogram and frees
    // hidden ones. True if the picture changed.
    bool pollSpectrogram(VulkanRenderer& r) {
      bool changed = false;
      if (spectro.job && spectro.job->done()) {
        spectro.spec = spectro.job->take();
        spectro.job.reset();
        if (spectro.spec.width > 0) spectro.tex = r.createSpectrogram(spectro.spec.width, spectro.spec.height);
        if (spectro.tex < 0) {
          hideSpectrogram();
        } else {
          r.updateSpectrogram(spectro.tex, 0, spectro.spec.width, spectro.spec.px.data(), (size_t)spectro.spec.width);
          spectro.spec.px = {};
          if (!live.handingOver) notice = "Spectrogram shown (o over the clip again to hide it)";
        }
        if (live.handingOver) endLiveSpectrogram();
        changed = true;
      }
      if (live.handingOver && !spectro.job) {   // the clip's spectrogram was hidden or failed
        endLiveSpectrogram();
        changed = true;
      }
      for (int t : spectroTexToFree) r.destroySpectrogram(t);
      changed |= !spectroTexToFree.empty();
      spectroTexToFree.clear();
      return changed;
    }

    // Draws a spectrogram texture holding columns [col0, col0 + cols) of an
    // image laid out as L, whose column 0 is centred on time tCentre0, over
    // times [tA, tB] and the pitches it covers, cut to the notes area
    void drawSpectrogramTexture(VulkanRenderer& r, Vec2 topLeft, Vec2 bottomRight, int tex,
                                const PitchSpectrogram& L, int col0, int cols, double tCentre0,
                                double tA, double tB, float opacity) {
      if (tex < 0 || cols <= 0) return;
      // Texel edge e (in columns) is at time tCentre0 + (e - 0.5) * secPerCol
      const double secPerCol = (double)L.hop / L.sampleRate;
      auto u = [&](double t) { return (float)(((t - tCentre0) / secPerCol + 0.5 - col0) / cols); };
      // Canvas octaves are log2(Hz / c4) + 4
      const double toOct = 4.0 - std::log2((double)c4);

      const Vec2 wTop = screenToWorld(topLeft, topLeft), wBottom = screenToWorld(topLeft, bottomRight);
      const double texStart = tCentre0 + (col0 - 0.5) * secPerCol, texEnd = texStart + cols * secPerCol;
      const double t0 = std::max({tA, texStart, (double)wTop.x}), t1 = std::min({tB, texEnd, (double)wBottom.x});
      const double o0 = std::max<double>(L.log2Lo + toOct, wBottom.y), o1 = std::min<double>(L.log2Hi() + toOct, wTop.y);
      if (t1 <= t0 || o1 <= o0) return;

      const Vec2 a = worldToScreen(topLeft, {(float)t0, (float)o0});
      const Vec2 b = worldToScreen(topLeft, {(float)t1, (float)o1});
      r.drawSpectrogram(tex, a.x, a.y, b.x, b.y, u(t0), (float)L.vAtLog2(o0 - toOct), u(t1),
                        (float)L.vAtLog2(o1 - toOct), opacity);
    }

    // The clip overlay (the clip as trimmed, where it plays) and the live one
    void drawSpectrogramOverlay(VulkanRenderer& r, Vec2 topLeft, Vec2 bottomRight) {
      if (!engine) return;
      const double sr = engine->sampleRate;
      if (spectro.tex >= 0) {
        ClipSpan sp;
        for (const ClipSpan& c : clipSpans())
          if (c.start->profile == spectro.track && c.start->id == spectro.clip) { sp = c; break; }
        // The clip's sample n plays at start->time + (n - startSample) / sampleRate
        if (const Clip* c = clipOf(sp.start))   // (if it's deleted, undo brings it back)
          drawSpectrogramTexture(r, topLeft, bottomRight, spectro.tex, spectro.spec, 0, spectro.spec.width,
                                 sp.start->time - c->startSample / sr, sp.start->time, sp.end->time, 0.85f);
      }
      if (live.an) {
        // The pass's sample n is heard at startTime + n / sampleRate
        const LiveSpectrogram& an = *live.an;
        const PitchSpectrogram& L = an.layout();
        const double secPerCol = (double)L.hop / L.sampleRate;
        const double tEnd = live.startTime + (an.doneMax() - 0.5) * secPerCol;
        for (int t = 0; t < (int)live.tiles.size(); t++)
          drawSpectrogramTexture(r, topLeft, bottomRight, live.tiles[t], L, t * an.tileWidth(), an.tileWidth(),
                                 live.startTime, live.startTime, tEnd, 0.85f);
      }
    }

    // Recording indicator, set by the main loop
    bool recording = false;
    float recordStartTime = 0.0f;

    // Esc: stops trimming / moving a clip, moving notes, or a selection box
    bool cancelEdit() {
      if (clipEdit.mode == CLIP_NONE && !moveSel.active && !box.active && !autoMove.active &&
          autoEdit.mode != AUTO_DRAG_BOX) return false;
      if (autoEdit.mode == AUTO_DRAG_BOX) autoEdit = {};
      autoMove = {};
      clipEdit = {};
      moveSel = {};
      box = {};
      return true;
    }

    // Clips play at their own speed whatever the tempo, so their length is
    // real time: these convert it to and from beats. Both need `engine`.
    float beatAfterSamples(float beat, double samples) const {
      return (float)g_tempoMap.beatAt(g_tempoMap.secondsAt(beat) + samples / engine->sampleRate);
    }
    double samplesBetween(float beatA, float beatB) const {
      return (g_tempoMap.secondsAt(beatB) - g_tempoMap.secondsAt(beatA)) * engine->sampleRate;
    }

    // Where the clip being edited would go with the cursor at `beat`: {start, end}
    std::pair<float, float> clipEditExtent(float beat) const {
      const ClipSpan& sp = clipEdit.span;
      float s0 = sp.start->beat, e0 = sp.end->beat;
      const float minLen = 1.0f / 32.0f;
      const Clip* c = clipOf(sp.start);
      switch (clipEdit.mode) {
        case CLIP_TRIM_START: {
          // Can't start before the clip's first sample
          float earliest = (c && engine) ? beatAfterSamples(s0, -(double)c->startSample) : s0;
          return {std::clamp(beat, std::min(earliest, e0 - minLen), e0 - minLen), e0};
        }
        case CLIP_TRIM_END: {
          // Can't end after the clip's last sample
          float latest = (c && engine) ? beatAfterSamples(s0, (double)(c->samples.size() - c->startSample)) : e0;
          return {s0, std::clamp(beat, s0 + minLen, std::max(latest, s0 + minLen))};
        }
        case CLIP_MOVE: {
          float start = std::max(0.0f, beat - clipEdit.grab);
          return {start, start + (e0 - s0)};
        }
        default:
          return {s0, e0};
      }
    }

    // Replaces an event with a copy at another beat (the tree is ordered by beat).
    Event* moveEvent(Event* ev, float beat) {
      Event* moved = new Event(beat, ev->type);
      moved->id = ev->id;
      moved->profile = ev->profile;
      moved->time = calc_time(beat);
      beatEvents.remove_event(ev);
      beatEvents.insert(moved);
      return moved;
    }

    void commitClipEdit(float beat) {
      pushUndo();
      auto [start, end] = clipEditExtent(beat);
      ClipSpan sp = clipEdit.span;
      if (clipEdit.mode == CLIP_TRIM_START && engine) {
        if (Clip* c = clipOf(sp.start)) {
          int64_t ss = (int64_t)c->startSample + std::llround(samplesBetween(sp.start->beat, start));
          c->startSample = (uint64_t)std::max<int64_t>(0, ss);
        }
      }
      if (std::abs(start - sp.start->beat) > 1e-6) moveEvent(sp.start, start);
      if (std::abs(end - sp.end->beat) > 1e-6)     moveEvent(sp.end, end);
      clipEdit = {};
    }

    // Drops references to events that were removed from beatEvents.
    void forgetEvents(const std::vector<Event*>& removed) {
      auto gone = [&](Event* e) { return e && std::find(removed.begin(), removed.end(), e) != removed.end(); };
      if (gone(clipEdit.span.start) || gone(clipEdit.span.end)) clipEdit = {};
      if (gone(originEv)) originEv = nullptr;
      if (gone(select1.note)) { select1 = {}; selectFirst = true; }
      if (gone(select2.note)) select2 = {};
      for (Event* e = beatEvents.get_first(); e; e = next(e))
        if (gone(e->origin)) e->origin = nullptr;
    }

    // ---- Sub-panels ----
    // The bottom of the note window holds two strips that share the notes'
    // time axis: perc lanes (one per perc track, in track order) and below
    // them audio lanes (one per audio track, where clips will go). Sizes are
    // in pixels; each strip scrolls when it has more lanes than fit.
    enum class Region { None, Notes, Perc, Audio };

    struct SubPanel {
        float top = 0, bottom = 0;     // screen y (y-up)
        float laneH = 0;
        float* scroll = nullptr;       // pixels scrolled past the first lane
        std::vector<int> lanes;        // track index per lane

        float height() const { return top - bottom; }
        float laneTop(int k) const { return top + *scroll - k * laneH; }
        float maxScroll() const { return std::max(0.0f, lanes.size() * laneH - height()); }
        // Lane under screen y, snapped to the nearest lane; -1 if there are none
        int laneAt(float y) const {
            if (lanes.empty()) return -1;
            int k = (int)std::floor((top + *scroll - y) / laneH);
            return std::clamp(k, 0, (int)lanes.size() - 1);
        }
    };

    static constexpr float PERC_LANE_H  = 34.0f;   // fits a 30px rhythm line
    static constexpr float AUDIO_LANE_H = 34.0f;
    static constexpr float SUB_DIVIDER  = 2.0f;

    float percPanelH  = 3 * PERC_LANE_H;
    float audioPanelH = 2 * AUDIO_LANE_H;
    float percScroll  = 0.0f;
    float audioScroll = 0.0f;
    float noteWindowH = 0.0f;           // from the last draw, for clamping
    Region hoverRegion = Region::None;  // where the cursor was on the last draw
    std::deque<std::string> laneLabels; // the renderer keeps char*s until the frame is drawn

    // Each strip is at least one lane tall and at most 40% of the window.
    void clampSubPanels() {
        float maxH = noteWindowH * 0.4f;
        percPanelH  = std::clamp(percPanelH,  PERC_LANE_H,  std::max(PERC_LANE_H,  maxH));
        audioPanelH = std::clamp(audioPanelH, AUDIO_LANE_H, std::max(AUDIO_LANE_H, maxH));
    }

    // Up/Down arrows: grow (+1) or shrink (-1) the strip under the cursor by
    // one lane (the perc strip when the cursor isn't over the audio strip).
    void resizeSubPanel(int dir) {
        if (hoverRegion == Region::Audio) audioPanelH += dir * AUDIO_LANE_H;
        else                              percPanelH  += dir * PERC_LANE_H;
        clampSubPanels();
    }

    // A rect clipped to the vertical extent of a panel (and the window's x).
    static void panelRect(VulkanRenderer& r, const SubPanel& p, float x1, float x2,
                          float x, float y, float w, float h, ui::Color c) {
        float l = std::max(x, x1), rr = std::min(x + w, x2);
        float bt = std::max(y, p.bottom), tp = std::min(y + h, p.top);
        if (rr > l && tp > bt) r.addRect(l, bt, rr - l, tp - bt, c.r, c.g, c.b);
    }

    // Background, lanes, beat lines and playhead of one strip.
    void drawSubPanel(VulkanRenderer& r, const SubPanel& p, float x1, float x2,
                      const std::vector<std::pair<float, bool>>& beatXs,
                      float playheadX, float loopX, const char* emptyText) {
        const ui::Color bg = {0.17f, 0.17f, 0.19f};
        panelRect(r, p, x1, x2, x1, p.bottom, x2 - x1, p.height(), bg);

        for (int k = 0; k < (int)p.lanes.size(); k++) {
            float top = p.laneTop(k), bottom = top - p.laneH;
            if (bottom >= p.top || top <= p.bottom) continue;
            if (k % 2) panelRect(r, p, x1, x2, x1, bottom, x2 - x1, p.laneH, {0.20f, 0.20f, 0.22f});
            panelRect(r, p, x1, x2, x1, bottom, x2 - x1, 1, {0.12f, 0.12f, 0.13f});   // separator
            const Track& t = g_tracks[p.lanes[k]];
            panelRect(r, p, x1, x2, x1, bottom, 4, p.laneH, t.color);                // colour tab
        }

        for (auto [x, whole] : beatXs) {
            ui::Color c = whole ? ui::Color{0.36f, 0.36f, 0.45f} : ui::Color{0.26f, 0.26f, 0.31f};
            panelRect(r, p, x1, x2, x, p.bottom, 1, p.height(), c);
        }
        panelRect(r, p, x1, x2, loopX, p.bottom, 1, p.height(), {0.235f, 0.235f, 0.235f});
        panelRect(r, p, x1, x2, playheadX, p.bottom, 1, p.height(), {0.784f, 0.08f, 0.08f});

        // Track names, only on lanes that are fully visible (text isn't clipped)
        const glm::vec4 white(0.85f, 0.85f, 0.85f, 1.0f);
        for (int k = 0; k < (int)p.lanes.size(); k++) {
            float top = p.laneTop(k), bottom = top - p.laneH;
            if (bottom < p.bottom - 0.5f || top > p.top + 0.5f) continue;
            laneLabels.push_back(g_tracks[p.lanes[k]].name);
            r.addText(laneLabels.back().c_str(), x1 + 8, bottom + 3, 13.0f, white);
        }
        if (p.lanes.empty() && p.height() >= 16) {
            r.addText(emptyText, x1 + 8, p.top - 16, 13.0f, glm::vec4(0.5f, 0.5f, 0.5f, 1.0f));
        }
    }

    // Transform: world -> screen
    Vec2 worldToScreen(Vec2 topLeft, Vec2 w) const {
        // y increases upward in world, downward on screen → invert with (y0 - y)
        float sxp = topLeft.x + (w.x - x0) * sx;
        float syp = topLeft.y + (w.y - y0) * sy;
        return {sxp, syp};
    }
    // Transform: screen -> world
    Vec2 screenToWorld(Vec2 topLeft, Vec2 s) const {
        float wx = x0 + (s.x - topLeft.x) / sx;
        float wy = y0 + (s.y - topLeft.y) / sy;
        return {wx, wy};
    }

    Ratio calculateRoot(std::vector<Ratio> octaves) {
        // Algorithm: take frequencies a, b, c etc. divide a by b, find simplest fraction with
        // Integers, divide a by the numerator (or b by the denominator), then repeat the process
        // with that new number n, c, etc. until you only have one number.
        Ratio root = octaves[0];
        for (int i = 1; i < (int)octaves.size(); i++) {
          Ratio div = divideR(root, octaves[i]);
          root.den *= div.num;
          root = simplifyR(root);
        }
        return root;
    }

    // Scale mode: a line across the window at every degree of the scale, in
    // every octave on screen (the 1s brighter). Returns the degree nearest
    // to octave y, or {0, 0} if none is on screen.
    Ratio drawScale(VulkanRenderer& renderer, Vec2 topLeft, Vec2 bottomRight, float y) {
      static const Ratio major[] = {{1, 1}, {9, 8}, {5, 4}, {4, 3}, {3, 2}, {5, 3}, {15, 8}};
      static const Ratio minor[] = {{1, 1}, {9, 8}, {6, 5}, {4, 3}, {3, 2}, {8, 5}, {9, 5}};
      const Ratio* degrees = scaleMinor ? minor : major;
      const float bottom = screenToWorld(topLeft, bottomRight).y, top = screenToWorld(topLeft, topLeft).y;
      Ratio octave = scaleRoot;   // the 1 of the octave being drawn
      for (int i = 0; i < 40 && ratio_to_octave(octave) > bottom; i++) octave = multiplyR(octave, {1, 2});
      Ratio nearest{0, 0};
      float best = 1e9f;
      for (int i = 0; i < 40 && ratio_to_octave(octave) <= top; i++) {
        for (int d = 0; d < 7; d++) {
          Ratio r = multiplyR(octave, degrees[d]);
          float oct = ratio_to_octave(r);
          if (oct < bottom || oct > top) continue;
          float sy = worldToScreen(topLeft, {0.0f, oct}).y;
          if (d == 0) addCanvasRect(renderer, topLeft, bottomRight, topLeft.x, sy, bottomRight.x - topLeft.x, 1, 0.55, 0.8, 1.0);
          else        addCanvasRect(renderer, topLeft, bottomRight, topLeft.x, sy, bottomRight.x - topLeft.x, 1, 0.22, 0.32, 0.42);
          if (std::abs(oct - y) < best) { best = std::abs(oct - y); nearest = r; }
        }
        octave = multiplyR(octave, {2, 1});
      }
      return nearest;
    }

    Ratio snapRootHarmonics(Vec2 unsnappedHoverW, Ratio root) {
      Ratio closest = {99999999, 1};
      Ratio current = root;
      while (true) {
        if (std::abs(unsnappedHoverW.y - ratio_to_octave(current)) < std::abs(unsnappedHoverW.y - ratio_to_octave(closest)))
          closest = current;
        else
          break;
        current = addR(current, root);
      }
      return closest;
    }

    Ratio drawFundamental(VulkanRenderer& renderer, Vec2 topLeft, Vec2 bottomRight, float start, float end, std::vector<Event*> currentEvs) {
      bool allConstant = true;
      Ratio root{0,0};
      for  (int i = 0; i < (int)currentEvs.size(); i++) {
        if (!(currentEvs[i]->isConstant())) {
          allConstant = false;
        }
      }

      int height = 0;
      if (allConstant) {
        std::vector<Ratio> octaves;
        for (int i = 0; i < (int)currentEvs.size(); i++) {
          octaves.push_back(currentEvs[i]->ratio);
        }
        root = calculateRoot(octaves);

        Ratio currentFreq = root;
        while (true) {
          Vec2 a = worldToScreen(topLeft, { start, ratio_to_octave(currentFreq) });
          Vec2 b = worldToScreen(topLeft, { end, ratio_to_octave(currentFreq) });
          if (a.y - height < 2) {
            if (height == 0) {
              currentFreq = addR(currentFreq, root);
              continue;
            } else
              break;
          }
          height = a.y;
          if (a.y > topLeft.y)
            break;
          else if (a.y > bottomRight.y) {
            addCanvasRect(renderer, topLeft, bottomRight, a.x, a.y - 1, b.x - a.x, 1, 1.0, 0.0, 1.0);
          }
          currentFreq = addR(currentFreq, root);
        }

      }
      return root;
    }

    // Round a value to nearest step (for snapping)
    static float snap(float v, float step) {
        return step > 0.f ? std::round(v / step) * step : v;
    }

    float snap_beat(const Event* node, float v, float closest) {
        if (!node) return 999999999.0f;
        float current = snap_beat(node->left, v, closest);
        if (node->type == EV_BEAT) {
            if (std::abs(node->beat - v) > std::abs(current - v)) {
                return current;
            } else {
                current = node->beat;
            }
      }
        float rightVal = snap_beat(node->right, v, current);
        if (std::abs(rightVal - v) > std::abs(current - v))
          return current;
        else
          return rightVal;
    }

    void drawNumber(int n, Vec2 p, VulkanRenderer& renderer, Vec2 topLeft, Vec2 bottomRight) {
      int current = n % 10;
      // Draw current;
      switch (current) {
        case 0:
          addCanvasRect(renderer, topLeft, bottomRight, p.x, p.y - 2, 3, 5, 0.47, 0.47, 0.63);
          addCanvasRect(renderer, topLeft, bottomRight, p.x + 1, p.y - 1, 1, 3, 0.0, 0.0, 0.0);
          break;
        case 1:
          addCanvasRect(renderer, topLeft, bottomRight, p.x, p.y - 2, 1, 5, 0.47, 0.47, 0.63);
          break;
        case 2:
          addCanvasRect(renderer, topLeft, bottomRight, p.x, p.y - 2, 3, 5, 0.47, 0.47, 0.63);
          addCanvasRect(renderer, topLeft, bottomRight, p.x + 1, p.y - 1, 2, 1, 0.0, 0.0, 0.0);
          addCanvasRect(renderer, topLeft, bottomRight, p.x, p.y + 1, 2, 1, 0.0, 0.0, 0.0);
          break;
        case 3:
          addCanvasRect(renderer, topLeft, bottomRight, p.x, p.y - 2, 3, 5, 0.47, 0.47, 0.63);
          addCanvasRect(renderer, topLeft, bottomRight, p.x, p.y + 1, 2, 1, 0.0, 0.0, 0.0);
          addCanvasRect(renderer, topLeft, bottomRight, p.x, p.y - 1, 2, 1, 0.0, 0.0, 0.0);
          break;
        case 4:
          addCanvasRect(renderer, topLeft, bottomRight, p.x, p.y, 3, 3, 0.47, 0.47, 0.63);
          addCanvasRect(renderer, topLeft, bottomRight, p.x + 1, p.y + 1, 1, 2, 0.0, 0.0, 0.0);
          addCanvasRect(renderer, topLeft, bottomRight, p.x + 2, p.y - 2, 1, 2, 0.47, 0.47, 0.63);
          break;
        case 5:
          addCanvasRect(renderer, topLeft, bottomRight, p.x, p.y - 2, 3, 5, 0.47, 0.47, 0.63);
          addCanvasRect(renderer, topLeft, bottomRight, p.x + 1, p.y + 1, 2, 1, 0.0, 0.0, 0.0);
          addCanvasRect(renderer, topLeft, bottomRight, p.x, p.y - 1, 2, 1, 0.0, 0.0, 0.0);
          break;
        case 6:
          addCanvasRect(renderer, topLeft, bottomRight, p.x, p.y - 2, 3, 5, 0.47, 0.47, 0.63);
          addCanvasRect(renderer, topLeft, bottomRight, p.x + 1, p.y + 1, 2, 1, 0.0, 0.0, 0.0);
          addCanvasRect(renderer, topLeft, bottomRight, p.x + 1, p.y - 1, 1, 1, 0.0, 0.0, 0.0);
          break;
        case 7:
          addCanvasRect(renderer, topLeft, bottomRight, p.x, p.y + 2, 3, 1, 0.47, 0.47, 0.63);
          addCanvasRect(renderer, topLeft, bottomRight, p.x + 2, p.y - 2, 1, 5, 0.47, 0.47, 0.63);
          break;
        case 8:
          addCanvasRect(renderer, topLeft, bottomRight, p.x, p.y - 2, 3, 5, 0.47, 0.47, 0.63);
          addCanvasRect(renderer, topLeft, bottomRight, p.x + 1, p.y + 1, 1, 1, 0.0, 0.0, 0.0);
          addCanvasRect(renderer, topLeft, bottomRight, p.x + 1, p.y - 1, 1, 1, 0.0 ,0.0 ,0.0);
          break;
        case 9:
          addCanvasRect(renderer, topLeft, bottomRight, p.x, p.y - 2, 3, 5, 0.47, 0.47, 0.63);
          addCanvasRect(renderer, topLeft, bottomRight, p.x + 1, p.y + 1, 1, 1, 0.0, 0.0, 0.0);
          addCanvasRect(renderer, topLeft, bottomRight, p.x, p.y - 1, 2, 1, 0.0, 0.0, 0.0);
          break;
        default:
          break;
      }
      if (n != current)
        drawNumber((n - current) / 10, { p.x - 4, p.y }, renderer, topLeft, bottomRight);
    }

    void drawRhythmLine(Event* ev, Vec2 s0, Vec2 range, VulkanRenderer& renderer, Vec2 topLeft, Vec2 bottomRight) {
        (void)range;
        addCanvasRect(renderer, topLeft, bottomRight, s0.x, s0.y - 15, 1, 30, 0.47, 0.47, 0.63);
        float beat = ev->beat;
        int skipCount = 0;
        int offset = 15;
        printf("s0.x: %f, beat: %f\n", s0.x, beat);
        for (int i = 0; i < (int)ev->primeFactors.size(); i++) {
          if (ev->primeFactors[i] == 0) {
            skipCount++;
          } else {
            printf("i: %d\n", i);
            // Draw the skip marker then the tails
            if (skipCount > 0) {
              printf("skip: %d\n", skipCount);
              addCanvasRect(renderer, topLeft, bottomRight, s0.x, s0.y + offset, 3, 1, 0.47, 0.47, 0.63);
              if (skipCount > 1) {
                std::string st = std::to_string(skipCount);
                drawNumber(skipCount, { s0.x + 4, s0.y + offset}, renderer, topLeft, bottomRight);
              }
              offset -= 6;
              skipCount = 0;
            }
            int offsetX = 3;
            addCanvasRect(renderer, topLeft, bottomRight, s0.x, s0.y + offset, 3, 1, 0.47, 0.47, 0.63);
            for (int j = 0; j < (int)ev->primeFactors[i]; j++) {
              addCanvasRect(renderer, topLeft, bottomRight, s0.x + offsetX, s0.y + offset, 1, 4, 0.47, 0.47, 0.63);
              if (j != (int)ev->primeFactors[i] - 1)
                addCanvasRect(renderer, topLeft, bottomRight, s0.x + offsetX, s0.y + offset, 2, 1, 0.47, 0.47, 0.63);
              offsetX += 2;
            }
            offset -= 5;
          }
        }
    }

    void draw_rhythm_line(Event* beatEv, VulkanRenderer& renderer, Vec2 topLeft, Vec2 bottomRight) {
      Event* current = beatEv;
      std::vector<float> simultaneous;
      while (current && std::abs(current->beat - beatEv->beat) < 1e-6) {
        if (current->type == EV_NOTE_START || current->type == EV_NOTE_END) {
          if (!(current->ratio.num == 0 && current->ratio.den == 0))
            simultaneous.push_back(ratio_to_octave(current->ratio));
          else {
            Event* evi = prev(current);
            while (evi && evi->id != current->id)
              evi = prev(evi);
            if (evi)
              simultaneous.push_back(ratio_to_octave(evi->ratio));
          }
        }
        current = prev(current);
      }
      current = beatEv;
      while (current && std::abs(current->beat - beatEv->beat) < 1e-6) {
        if (current->type == EV_NOTE_START || current->type == EV_NOTE_END) {
          if (!(current->ratio.num == 0 && current->ratio.den == 0))
            simultaneous.push_back(ratio_to_octave(current->ratio));
          else {
            Event* evi = prev(current);
            while (evi->id != current->id)
              evi = prev(evi);
            if (evi)
              simultaneous.push_back(ratio_to_octave(evi->ratio));
          }
        }
        current = next(current);
      }
      if (simultaneous.empty()) {
        Vec2 ap = worldToScreen(topLeft, { beatEv->time, 0.0f });
        ap.y = (topLeft.y + bottomRight.y) / 2.0f;
        drawRhythmLine(beatEv, ap, {beatEv->beatL, beatEv->beatR}, renderer, topLeft, bottomRight);
      } else {
        // Draw it on each of the simultaneous Notes
        for (int i = 0; i < (int)simultaneous.size(); i++) {
          Vec2 ap = worldToScreen(topLeft, { beatEv->time, simultaneous[i]});
          drawRhythmLine(beatEv, ap, {beatEv->beatL, beatEv->beatR}, renderer, topLeft, bottomRight);
        }
      }
    }

    Vec2 prevHover = {0.0f, 0.0f};

    bool containsKey(std::vector<char> keys, char c) {
        for (const auto& k : keys) {
            if (k == c)
                return true;
        }
        return false;
    }

    int numberContained(std::vector<char> keys) {
        for (const auto& k : keys) {
            if (k == '0')
                return 0;
            if (k == '1')
                return 1;
            if (k == '2')
                return 2;
            if (k == '3')
                return 3;
            if (k == '4')
                return 4;
            if (k == '5')
                return 5;
            if (k == '6')
                return 6;
            if (k == '7')
                return 7;
            if (k == '8')
                return 8;
            if (k == '9')
                return 9;
        }
        return -1;
    }

    // ---- Automation mode (Tab) ----
    // The notes area becomes an editor for one lane of the current track:
    // the one picked with the button on its row. For a plugin parameter,
    // click or drag on empty space to draw the curve, drag a point to move
    // it and d deletes the point under the cursor. For Velocity, click or
    // drag across the notes / blips to set theirs.
    bool autoMode = false;
    int  globalLane = -1;  // GlobalLane being shown instead of the track's lane, or -1
    int  lastClick = 0;   // click as of the previous draw, to tell presses from holds

    enum AutoDrag { AUTO_DRAG_NONE, AUTO_DRAG_POINT, AUTO_DRAG_PENCIL, AUTO_DRAG_VELOCITY, AUTO_DRAG_BOX };
    struct AutoEdit {
      AutoDrag mode = AUTO_DRAG_NONE;
      int      track = -1, plugin = 0;
      uint32_t param = 0;
      size_t   point = 0;               // point being dragged (velocity: the hit's id)
      float    lo = 0, hi = 0, last = 0; // pencil: beats the stroke has covered, and where it is
      float    lastX = 0;               // velocity: cursor x on the previous draw
      float    boxBeat = 0, boxValue = 0; // box select: the corner it started from
    } autoEdit;

    // Selected points of one automation lane (Shift+drag), kept by beat
    // since indices shift as points come and go. c copies them, v pastes,
    // m picks them up to move (click puts them down), d deletes them.
    struct AutoSel {
      int key = INT32_MIN, plugin = 0;
      uint32_t param = 0;
      std::vector<float> beats;   // sorted
    } autoSel;
    std::vector<AutoPoint> autoClip;   // copied points, beats relative to the first
    struct AutoMove {
      bool active = false;
      float anchorBeat = 0, anchorValue = 0;   // cursor when m was pressed
    } autoMove;

    // Parameter picker, opened by the button on the track's row. Typing filters it.
    struct PickerEntry { int plugin; uint32_t param; std::string name; };
    struct Picker {
      bool open = false;
      int track = -1;
      std::string filter;
      float scroll = 0.0f;
      std::vector<PickerEntry> entries;
    } picker;

    void openPicker(int t) {
      picker = {};
      if (t < 0 || t >= (int)g_tracks.size()) return;
      picker.open = true;
      picker.track = t;
      picker.entries.push_back({AUTO_TRACK_GAIN, 0, "Gain"});
      if (g_tracks[t].type != TrackType::Audio)
        picker.entries.push_back({AUTO_VELOCITY, 0, "Velocity"});
      if (!engine) return;
      for (int k = 0;; k++) {
        vst3::Plugin* p = engine->plugin(t, k);
        if (!p) { if (k == AUTO_INSTRUMENT) continue; break; }
        for (const vst3::ParamInfo& pi : p->parameters())
          picker.entries.push_back({k, pi.id, p->name() + ": " + pi.name});
      }
    }

    std::vector<const PickerEntry*> pickerMatches() const {
      auto lower = [](std::string s) { for (char& c : s) c = (char)std::tolower((unsigned char)c); return s; };
      std::string f = lower(picker.filter);
      std::vector<const PickerEntry*> out;
      for (const PickerEntry& e : picker.entries)
        if (f.empty() || lower(e.name).find(f) != std::string::npos) out.push_back(&e);
      return out;
    }

    void choosePickerEntry(const PickerEntry& e) {
      int t = picker.track;
      if (t >= 0 && t < (int)g_tracks.size()) {
        Track& tr = g_tracks[t];
        tr.autoPlugin = e.plugin;
        tr.autoParam = e.param;
        tr.autoName = e.name;
        if (e.plugin >= 0 || e.plugin == AUTO_TRACK_GAIN) ensureAutoLane(t, e.plugin, e.param, e.name);
      }
      picker = {};
    }

    // A key typed while the picker is open: filters it; Enter picks the first match
    void pickerKey(int key) {
      std::string& f = picker.filter;
      if (key == '\r' || key == '\n') {
        auto m = pickerMatches();
        if (!m.empty()) { PickerEntry e = *m[0]; choosePickerEntry(e); }
      } else if (key == 8 || key == 127) {
        if (!f.empty()) f.pop_back();
        picker.scroll = 0;
      } else if (key >= 32 && key <= 126 && f.size() < 40) {
        f.push_back((char)key);
        picker.scroll = 0;
      }
    }

    // Beats <-> screen x in the notes area
    float xOfBeat(Vec2 topLeft, float beat) { return worldToScreen(topLeft, {calc_time(beat), 0.0f}).x; }
    float beatAtX(Vec2 topLeft, float x) {
      return std::max(0.0f, calc_beat(screenToWorld(topLeft, {x, 0.0f}).x));
    }

    void drawAutomation(VulkanRenderer& r, Vec2 topLeft, Vec2 bottomRight, Vec2 hover, bool hovered,
                        int click, const std::vector<char>& keys, int wheel) {
      const float x1 = topLeft.x, x2 = bottomRight.x, yb = bottomRight.y, yt = topLeft.y;
      const float ay0 = yb + 12, ay1 = yt - 30;   // value 0 and 1
      const bool pressed = click == 1 && lastClick != 1, held = click == 1;
      auto rect = [&](float x, float y, float w, float h, ui::Color c) {
        float l = std::max(x, x1), rr = std::min(x + w, x2);
        float bt = std::max(y, yb), tp = std::min(y + h, yt);
        if (rr > l && tp > bt) r.addRect(l, bt, rr - l, tp - bt, c.r, c.g, c.b);
      };
      auto yOf = [&](float v) { return ay0 + std::clamp(v, 0.0f, 1.0f) * (ay1 - ay0); };
      auto valueAtY = [&](float y) { return std::clamp((y - ay0) / (ay1 - ay0), 0.0f, 1.0f); };
      auto text = [&](std::string s, float x, float y, float size, glm::vec4 c) {
        laneLabels.push_back(std::move(s));
        r.addText(laneLabels.back().c_str(), x, y, size, c);
      };
      const glm::vec4 dim(0.6f, 0.6f, 0.6f, 1.0f), bright(0.95f, 0.95f, 0.95f, 1.0f);

      // Background, value grid, beat lines, loop end and playhead
      rect(x1, yb, x2 - x1, yt - yb, {0.05f, 0.05f, 0.06f});
      for (int k = 0; k <= 4; k++) {
        float y = ay0 + k * (ay1 - ay0) / 4;
        rect(x1, y, x2 - x1, 1, (k == 0 || k == 4) ? ui::Color{0.25f, 0.25f, 0.28f} : ui::Color{0.13f, 0.13f, 0.15f});
      }
      float t0 = std::max(0.0f, screenToWorld(topLeft, {x1, 0.0f}).x);
      float t1 = screenToWorld(topLeft, {x2, 0.0f}).x;
      if (t1 > t0) {
        int b0 = (int)std::floor(calc_beat(t0)), b1 = (int)std::ceil(calc_beat(t1));
        for (int i = std::max(b0, 0); i <= b1 && i - b0 < 2000; i++)
          rect(xOfBeat(topLeft, (float)i), ay0, 1, ay1 - ay0, i % 4 == 0 ? ui::Color{0.30f, 0.30f, 0.38f} : ui::Color{0.18f, 0.18f, 0.22f});
      }
      rect(worldToScreen(topLeft, {loop_end, 0.0f}).x, yb, 1, yt - yb, {0.235f, 0.235f, 0.235f});
      rect(worldToScreen(topLeft, {playhead_time, 0.0f}).x, yb, 1, yt - yb, {0.784f, 0.08f, 0.08f});

      if (picker.open) {
        drawPicker(r, x1, x2, yb, yt, hover, hovered, pressed, wheel);
        return;
      }

      // Edits one lane of points. Used for plugin parameters and global lanes.
      struct LaneView {
        AutoLane* lane = nullptr;
        int key = 0;                 // tells lanes apart in autoEdit, with plugin and param
        int plugin = 0;
        uint32_t param = 0;
        ui::Color color{};
        std::string title;
        std::function<std::string(float)> valueText;
        float idleValue = 0.0f;      // shown as a dashed line while the lane is empty
        bool idleAlways = false;     // keep the dashed line with points too; snapping lands on it exactly
        std::string emptyHint;
        float tolerance = 0.01f;     // how far simplifying a drawn stroke may stray
        bool snap = false;           // points go on rhythm divisions and whole numbers, unless Shift
        bool typed = false;          // g types an exact value
        bool gridLabels = false;     // name the value grid
        std::function<void()> onEdited;   // after an edit is finished, not during a drag
      };
      auto editLane = [&](LaneView& v) {
      text(v.title, x1 + 6, yt - 18, 13.0f, bright);
      AutoLane& lane = *v.lane;
      std::vector<AutoPoint>& pts = lane.points;
      const bool free = !v.snap || (SDL_GetModState() & KMOD_SHIFT);
      auto beatUnder = [&](float x) {
        float b = beatAtX(topLeft, x);
        return free ? b : snapToDivision(b);
      };
      auto valueUnder = [&](float y) {
        float val = valueAtY(y);
        if (free) return val;
        if (v.idleAlways && std::abs(y - yOf(v.idleValue)) < 6.0f) return v.idleValue;   // on the dashed line
        return valueFromTempo(std::round(tempoFromValue(val)));
      };
      bool finished = false;
      if (v.gridLabels)
        for (int k = 0; k <= 4; k++)
          text(v.valueText(k / 4.0f), x1 + 4, ay0 + k * (ay1 - ay0) / 4 + (k == 4 ? -14 : 3), 11.0f, dim);
      if (autoEdit.mode != AUTO_DRAG_NONE && (autoEdit.track != v.key || autoEdit.plugin != v.plugin || autoEdit.param != v.param))
        autoEdit = {};

      // Point under the cursor
      int hoverPt = -1;
      float best = 7.0f;
      for (size_t i = 0; hovered && i < pts.size(); i++) {
        float d = std::hypot(xOfBeat(topLeft, pts[i].beat) - hover.x, yOf(pts[i].value) - hover.y);
        if (d < best) { best = d; hoverPt = (int)i; }
      }
      // ---- Selection: which lane it's on, and dropping points that have gone ----
      if (autoSel.key != v.key || autoSel.plugin != v.plugin || autoSel.param != v.param) {
        autoSel = {v.key, v.plugin, v.param, {}};
        autoMove = {};
      }
      auto findPt = [&](float b) -> int {   // index of the point at beat b, or -1
        auto it = std::lower_bound(pts.begin(), pts.end(), b - 1e-5f,
                                   [](const AutoPoint& p, float x) { return p.beat < x; });
        return it != pts.end() && std::abs(it->beat - b) < 1e-5f ? (int)(it - pts.begin()) : -1;
      };
      auto& sel = autoSel.beats;
      sel.erase(std::remove_if(sel.begin(), sel.end(), [&](float b) { return findPt(b) < 0; }), sel.end());
      if (sel.empty()) autoMove = {};
      auto isSel = [&](float b) {
        auto it = std::lower_bound(sel.begin(), sel.end(), b - 1e-5f);
        return it != sel.end() && std::abs(*it - b) < 1e-5f;
      };
      // Puts points down, replacing what was in the beats they span; they become the selection
      auto placePoints = [&](const std::vector<AutoPoint>& np) {
        if (np.empty()) return;
        float lo = np.front().beat, hi = np.back().beat;
        pts.erase(std::remove_if(pts.begin(), pts.end(),
                                 [&](const AutoPoint& p) { return p.beat > lo - 1e-5f && p.beat < hi + 1e-5f; }),
                  pts.end());
        sel.clear();
        for (const AutoPoint& p : np) { putAutoPoint(pts, p.beat, p.value); sel.push_back(p.beat); }
        std::sort(sel.begin(), sel.end());
      };
      const bool idle = autoEdit.mode == AUTO_DRAG_NONE && !autoMove.active;
      bool consumed = false;   // the press was used up here

      // d: delete the selection, or the point under the cursor
      if (hovered && idle && containsKey(keys, 'd')) {
        std::lock_guard<std::mutex> lock(g_automationMutex);
        if (!sel.empty()) {
          pts.erase(std::remove_if(pts.begin(), pts.end(), [&](const AutoPoint& p) { return isSel(p.beat); }),
                    pts.end());
          sel.clear();
          finished = true;
        } else if (hoverPt >= 0) {
          pts.erase(pts.begin() + hoverPt);
          finished = true;
        }
        hoverPt = -1;
      }
      // c: copy the selection, or the point under the cursor
      if (hovered && idle && containsKey(keys, 'c')) {
        std::vector<AutoPoint> cp;
        for (const AutoPoint& p : pts) if (isSel(p.beat)) cp.push_back(p);
        if (cp.empty() && hoverPt >= 0) cp.push_back(pts[hoverPt]);
        if (!cp.empty()) {
          float b0 = cp.front().beat;
          for (AutoPoint& p : cp) p.beat -= b0;
          autoClip = std::move(cp);
        }
      }
      // v: paste the copied points from the cursor on
      if (hovered && idle && containsKey(keys, 'v') && !autoClip.empty()) {
        float b = beatUnder(hover.x);
        std::vector<AutoPoint> np = autoClip;
        for (AutoPoint& p : np) p.beat += b;
        std::lock_guard<std::mutex> lock(g_automationMutex);
        placePoints(np);
        hoverPt = -1;
        finished = true;
      }
      // m: pick up the selection (or the point under the cursor) to move it
      if (hovered && idle && containsKey(keys, 'm')) {
        if (sel.empty() && hoverPt >= 0) sel.push_back(pts[hoverPt].beat);
        if (!sel.empty()) autoMove = {true, beatUnder(hover.x), valueUnder(hover.y)};
      }
      // Where the picked-up points would go: same shape, shifted in time and value
      std::vector<AutoPoint> moved;
      if (autoMove.active) {
        std::vector<AutoPoint> src;
        for (const AutoPoint& p : pts) if (isSel(p.beat)) src.push_back(p);
        float vMin = 1, vMax = 0;
        for (const AutoPoint& p : src) { vMin = std::min(vMin, p.value); vMax = std::max(vMax, p.value); }
        float db = std::max(beatUnder(hover.x) - autoMove.anchorBeat, -src.front().beat);   // not before 0
        float dv = std::clamp(valueUnder(hover.y) - autoMove.anchorValue, -vMin, 1.0f - vMax);
        for (AutoPoint p : src) { p.beat += db; p.value += dv; moved.push_back(p); }
        if (hovered && pressed) {
          std::lock_guard<std::mutex> lock(g_automationMutex);
          pts.erase(std::remove_if(pts.begin(), pts.end(), [&](const AutoPoint& p) { return isSel(p.beat); }),
                    pts.end());
          placePoints(moved);
          moved.clear();
          autoMove = {};
          hoverPt = -1;
          finished = true;
          consumed = true;
        }
      }
      if (v.typed && hovered && autoEdit.mode == AUTO_DRAG_NONE && containsKey(keys, 'g')) {
        gainEdit = {};
        gainEdit.active = true;
        gainEdit.lane = globalLane;
        gainEdit.beat = hoverPt >= 0 ? pts[hoverPt].beat : beatUnder(hover.x);
      }

      if (consumed || autoMove.active) {
      } else if (hovered && pressed && hoverPt < 0 && (SDL_GetModState() & KMOD_SHIFT)) {
        autoEdit = {AUTO_DRAG_BOX, v.key, v.plugin, v.param};
        autoEdit.boxBeat = beatAtX(topLeft, hover.x);
        autoEdit.boxValue = valueAtY(hover.y);
      } else if (hovered && pressed) {
        float b = beatUnder(hover.x);
        if (hoverPt >= 0) {
          autoEdit = {AUTO_DRAG_POINT, v.key, v.plugin, v.param, (size_t)hoverPt};
        } else {
          std::lock_guard<std::mutex> lock(g_automationMutex);
          putAutoPoint(pts, b, valueUnder(hover.y));
          autoEdit = {AUTO_DRAG_PENCIL, v.key, v.plugin, v.param, 0, b, b, b};
        }
      } else if (autoEdit.mode == AUTO_DRAG_POINT) {
        if (!held) {
          autoEdit = {};
          finished = true;
        } else if (hovered && autoEdit.point < pts.size()) {
          // Moves between its neighbours, so the order (and its index) stays
          size_t i = autoEdit.point;
          float lo = i > 0 ? pts[i - 1].beat : 0.0f;
          float hi = i + 1 < pts.size() ? pts[i + 1].beat : 1e9f;
          std::lock_guard<std::mutex> lock(g_automationMutex);
          pts[i].beat = std::clamp(beatUnder(hover.x), lo, hi);
          pts[i].value = valueUnder(hover.y);
          hoverPt = (int)i;
        }
      } else if (autoEdit.mode == AUTO_DRAG_BOX) {
        float bx = xOfBeat(topLeft, autoEdit.boxBeat), by = yOf(autoEdit.boxValue);
        float l = std::min(bx, hover.x) - 4, rr = std::max(bx, hover.x) + 4;
        float lo = std::min(by, hover.y) - 4, hi = std::max(by, hover.y) + 4;
        if (!held) {
          sel.clear();
          for (const AutoPoint& p : pts) {
            float x = xOfBeat(topLeft, p.beat), y = yOf(p.value);
            if (x >= l && x <= rr && y >= lo && y <= hi) sel.push_back(p.beat);
          }
          autoEdit = {};
        } else {
          const ui::Color bc{0.95f, 0.85f, 0.3f};
          rect(l + 4, lo + 4, rr - l - 8, 1, bc);
          rect(l + 4, hi - 4, rr - l - 8, 1, bc);
          rect(l + 4, lo + 4, 1, hi - lo - 8, bc);
          rect(rr - 4, lo + 4, 1, hi - lo - 8, bc);
        }
      } else if (autoEdit.mode == AUTO_DRAG_PENCIL) {
        std::lock_guard<std::mutex> lock(g_automationMutex);
        if (!held) {
          simplifyAutoPoints(pts, autoEdit.lo, autoEdit.hi, v.tolerance);
          autoEdit = {};
          hoverPt = -1;   // indices changed
          finished = true;
        } else if (hovered) {
          // The stroke replaces whatever it passes over
          float b = beatUnder(hover.x);
          eraseAutoPoints(pts, autoEdit.last, b);
          putAutoPoint(pts, b, valueUnder(hover.y));
          autoEdit.last = b;
          autoEdit.lo = std::min(autoEdit.lo, b);
          autoEdit.hi = std::max(autoEdit.hi, b);
        }
      }

      // The curve, one screen column at a time; level before the first point
      // and after the last, as it plays. With no points, a dashed line at the
      // parameter's current value.
      const ui::Color tc = v.color;
      ui::Color lc = {tc.r * 0.9f, tc.g * 0.9f, tc.b * 0.9f};
      if (!pts.empty()) {
        float prevY = yOf(lane.valueAt(beatAtX(topLeft, x1)));
        for (float px = x1; px < x2; px += 1.0f) {
          float y = yOf(lane.valueAt(beatAtX(topLeft, px)));
          float lo = std::min(prevY, y), hi = std::max(prevY, y);
          rect(px, lo - 1, 1, hi - lo + 2, lc);
          prevY = y;
        }
        if (lane.held) text("Recording...", x1 + 6, yt - 36, 13.0f, glm::vec4(1.0f, 0.5f, 0.5f, 1.0f));
        if (v.idleAlways) {
          float y = yOf(v.idleValue);
          for (float px = x1; px < x2; px += 10.0f) rect(px, y, 5, 1, {0.45f, 0.45f, 0.5f});
        }
      } else {
        float y = yOf(v.idleValue);
        for (float px = x1; px < x2; px += 10.0f) rect(px, y, 5, 1, {0.45f, 0.45f, 0.5f});
        text(v.emptyHint, x1 + 6, yt - 36, 13.0f, dim);
      }
      for (size_t i = 0; i < pts.size(); i++) {
        float x = xOfBeat(topLeft, pts[i].beat);
        if (x < x1 || x > x2) continue;
        bool hot = (int)i == hoverPt;
        if (isSel(pts[i].beat)) {
          r.addCircle(x, yOf(pts[i].value), 6.0f, 0.95f, 0.85f, 0.3f);
          r.addCircle(x, yOf(pts[i].value), 3.5f, 0.1f, 0.1f, 0.1f);
        }
        if (hot) r.addCircle(x, yOf(pts[i].value), 5.0f, 0.95f, 0.95f, 0.95f);
        else     r.addCircle(x, yOf(pts[i].value), 3.0f, tc.r, tc.g, tc.b);
      }
      // Points being moved: where they'd land, joined up
      for (size_t i = 0; i < moved.size(); i++) {
        float x = xOfBeat(topLeft, moved[i].beat), y = yOf(moved[i].value);
        if (i > 0) {
          float px = xOfBeat(topLeft, moved[i - 1].beat), py = yOf(moved[i - 1].value);
          for (float sx = std::max(px, x1); sx < std::min(x, x2); sx += 1.0f) {
            float yy = py + (y - py) * (sx - px) / std::max(x - px, 1e-3f);
            rect(sx, yy, 1, 1, {0.95f, 0.95f, 0.95f});
          }
        }
        if (x >= x1 && x <= x2) r.addCircle(x, y, 4.0f, 0.95f, 0.95f, 0.95f);
      }
      if (autoMove.active)
        text("Moving " + std::to_string(moved.size()) + " point" + (moved.size() == 1 ? "" : "s") +
             ": click to put down, Esc to cancel", x1 + 70, yt - 36, 13.0f, glm::vec4(0.95f, 0.85f, 0.3f, 1.0f));

      // Value under the cursor (or of the point being moved)
      if (hovered) {
        float b = hoverPt >= 0 ? pts[hoverPt].beat : beatUnder(hover.x);
        float val = hoverPt >= 0 ? pts[hoverPt].value : valueUnder(hover.y);
        char buf[32];
        std::snprintf(buf, sizeof buf, "beat %.2f   ", b);
        text(buf + v.valueText(val),
             std::clamp(hover.x + 10, x1 + 4, x2 - 220), std::clamp(hover.y + 10, yb + 4, yt - 52), 12.0f, bright);
      }
      if (finished && v.onEdited) v.onEdited();
      };

      // ---- A global lane ----
      if (globalLane >= 0) {
        const bool tempo = globalLane == GLOBAL_TEMPO;
        LaneView view;
        view.lane = &g_globalLanes[globalLane];
        view.key = -2 - globalLane;
        view.color = tempo ? ui::Color{0.95f, 0.75f, 0.3f} : ui::Color{0.4f, 0.85f, 0.6f};
        view.typed = view.gridLabels = true;
        std::string hints = "    click / drag: draw  |  drag a point: move  |  g: type a value  |  Shift+drag: select  |  c / v: copy / paste  |  m: move  |  d: delete";
        if (tempo) hints += "  |  dashed line: base tempo (snaps to it)  |  Shift: don't snap";
        view.title = std::string(tempo ? "Tempo" : "Master gain") + " (global)" + hints + "  |  Tab: back to notes";
        if (tempo) {
          view.idleValue = valueFromTempo(g_baseBpm);
          view.idleAlways = true;   // the base tempo, to start a change from where the song was
          view.emptyHint = "No tempo changes yet: the BPM slider sets the tempo until the first point goes in";
          view.tolerance = 0.002f;
          view.snap = true;
          view.valueText = [](float val) {
            char buf[16];
            std::snprintf(buf, sizeof buf, "%.4g BPM", tempoFromValue(val));
            return std::string(buf);
          };
          view.onEdited = [this] { applyTempo(); };
        } else {
          view.idleValue = 1.0f;
          view.emptyHint = "No master gain changes yet: click or drag to draw a fade";
          view.valueText = [](float val) {
            if (val <= 0.0f) return std::string("silent");
            char buf[16];
            std::snprintf(buf, sizeof buf, "%.1f dB", masterDbFromValue(val) + 0.0f);   // no "-0.0"
            return std::string(buf);
          };
        }
        editLane(view);
        return;
      }

      const int t = g_currentTrack;
      if (t < 0 || t >= (int)g_tracks.size()) return;
      Track& tr = g_tracks[t];
      const ui::Color tc = tr.color;
      std::string title = "Automation  |  " + tr.name + ": " + autoTargetName(tr);
      if (autoEdit.track != t) autoEdit = {};

      // ---- Velocity: one stem per note / blip of the track ----
      if (tr.autoPlugin == AUTO_VELOCITY && tr.type != TrackType::Audio) {
        text(title + "    drag a note: set its velocity  |  drag between notes: paint across them  |  Tab: back to notes", x1 + 6, yt - 18, 13.0f, bright);
        int type = tr.type == TrackType::Perc ? EV_PERC : EV_NOTE_START;
        std::vector<Event*> hits;
        for (Event* e = beatEvents.get_first(); e; e = next(e))
          if (e->type == type && e->profile == t) hits.push_back(e);

        struct Stem { Event* e; float x; };
        std::vector<Stem> stems;
        for (Event* e : hits) stems.push_back({e, worldToScreen(topLeft, {e->time, 0.0f}).x});

        // The one hit under the cursor: of the stems near it, the one whose
        // head is closest. Notes at the same time stack up on one stem, and
        // only this one is highlighted and moved.
        Event* nearest = nullptr;
        float best = 1e9f;
        for (const Stem& st : stems) {
          if (!hovered || std::abs(st.x - hover.x) > 5.0f) continue;
          float d = std::hypot(st.x - hover.x, yOf(gainDbToVelocity(st.e->gainDb)) - hover.y);
          if (d < best) { best = d; nearest = st.e; }
        }
        const bool onHead = nearest != nullptr;

        // A press on a stem drags just that one hit up and down; a press
        // away from every stem paints the stems the cursor passes over
        if (hovered && pressed) {
          autoEdit = {onHead ? AUTO_DRAG_POINT : AUTO_DRAG_VELOCITY, t};
          autoEdit.point = onHead ? nearest->id : 0;
        }
        if (autoEdit.mode == AUTO_DRAG_POINT) {
          if (!held) autoEdit = {};
          else
            for (const Stem& st : stems)
              if (st.e->id == autoEdit.point) { st.e->gainDb = velocityToGainDb(valueAtY(hover.y)); nearest = st.e; }
        } else if (autoEdit.mode == AUTO_DRAG_VELOCITY) {
          if (!held) {
            autoEdit = {};
          } else if (hovered) {
            float from = pressed ? hover.x : autoEdit.lastX;
            float lo = std::min(from, hover.x) - 3, hi = std::max(from, hover.x) + 3;
            float db = velocityToGainDb(valueAtY(hover.y));
            for (const Stem& st : stems)
              if (st.x >= lo && st.x <= hi) st.e->gainDb = db;
          }
          autoEdit.lastX = hover.x;
        }

        // The selected hit last, so it's drawn over the others on its stem
        std::stable_partition(stems.begin(), stems.end(), [&](const Stem& st) { return st.e != nearest; });
        for (const Stem& st : stems) {
          if (st.x < x1 - 4 || st.x > x2 + 4) continue;
          float y = yOf(gainDbToVelocity(st.e->gainDb));
          ui::Color c = st.e == nearest ? ui::Color{0.95f, 0.95f, 0.95f} : tc;
          rect(st.x - 1, ay0, 2, y - ay0, {c.r * 0.7f, c.g * 0.7f, c.b * 0.7f});
          if (st.x >= x1 && st.x <= x2) r.addCircle(st.x, y, st.e == nearest ? 5.0f : 4.0f, c.r, c.g, c.b);
        }
        if (nearest) {
          char buf[48];
          std::snprintf(buf, sizeof buf, "vel %d (%+.1f dB)",
                        (int)std::lround(gainDbToVelocity(nearest->gainDb) * 127), nearest->gainDb);
          float x = 0;
          for (const Stem& st : stems) if (st.e == nearest) x = st.x;
          text(buf, std::clamp(x + 8, x1 + 4, x2 - 120), std::min(yOf(gainDbToVelocity(nearest->gainDb)) + 8, yt - 34), 12.0f, bright);
        }
        if (hits.empty())
          text(std::string("No ") + (type == EV_PERC ? "blips" : "notes") + " on this track yet", x1 + 6, yt - 36, 13.0f, dim);
        return;
      }

      // ---- The track's gain ----
      if (tr.autoPlugin == AUTO_TRACK_GAIN) {
        LaneView view;
        view.lane = ensureAutoLane(t, AUTO_TRACK_GAIN, 0, "Gain");
        if (!view.lane) return;
        view.key = t;
        view.plugin = AUTO_TRACK_GAIN;
        view.color = tc;
        view.gridLabels = true;
        view.title = title + "    click / drag: draw  |  drag a point: move  |  Shift+drag: select  |  c / v: copy / paste  |  m: move  |  d: delete  |  Tab: back to notes";
        view.idleValue = valueFromTrackDb(tr.gainDb);
        view.emptyHint = "No gain automation yet: click or drag to draw some, or turn on Rec and move the "
                         "track's fader while playing. While the lane has points it sets the track's gain.";
        view.tolerance = 0.004f;
        view.valueText = [](float v) {
          float db = trackDbFromValue(v);
          if (db <= TRACK_GAIN_MIN_DB) return std::string("silent");
          char buf[16];
          std::snprintf(buf, sizeof buf, "%+.1f dB", db);
          return std::string(buf);
        };
        editLane(view);
        return;
      }

      // ---- A plugin parameter ----
      if (tr.autoPlugin < 0) {
        text(title + "    pick a parameter with the Auto button on the track  |  Tab: back to notes", x1 + 6, yt - 18, 13.0f, bright);
        return;
      }
      vst3::Plugin* plug = engine ? engine->plugin(t, tr.autoPlugin) : nullptr;
      LaneView view;
      view.lane = ensureAutoLane(t, tr.autoPlugin, tr.autoParam, tr.autoName);
      if (!view.lane) return;
      view.key = t;
      view.plugin = tr.autoPlugin;
      view.param = tr.autoParam;
      view.color = tc;
      view.title = title + (plug ? "" : " (plugin not loaded)") +
                   "    click / drag: draw  |  drag a point: move  |  Shift+drag: select  |  c / v: copy / paste  |  m: move  |  d: delete  |  Tab: back to notes";
      view.idleValue = plug ? (float)plug->paramValue(tr.autoParam) : 0.0f;
      view.emptyHint = "No automation yet: click or drag to draw some, or turn on Rec and move the control in the plugin while playing";
      const uint32_t param = tr.autoParam;
      view.valueText = [plug, param](float v) {
        char buf[16];
        std::snprintf(buf, sizeof buf, "%.0f%%", v * 100.0f);
        std::string shown = plug ? plug->paramText(param, v) : "";
        return std::string(buf) + (shown.empty() ? "" : "   " + shown);
      };
      editLane(view);
    }

    void drawPicker(VulkanRenderer& r, float x1, float x2, float yb, float yt, Vec2 hover,
                    bool hovered, bool pressed, int wheel) {
      const float rowH = 18.0f;
      const float listTop = yt - 46;
      auto text = [&](std::string s, float x, float y, float size, glm::vec4 c) {
        laneLabels.push_back(std::move(s));
        r.addText(laneLabels.back().c_str(), x, y, size, c);
      };
      std::string who = picker.track >= 0 && picker.track < (int)g_tracks.size() ? g_tracks[picker.track].name : "";
      text("Automate " + who + ":  type to filter  |  click or Enter to pick  |  Esc: cancel", x1 + 6, yt - 18, 13.0f,
           glm::vec4(0.95f, 0.95f, 0.95f, 1.0f));
      text("Filter: " + picker.filter + "_", x1 + 6, yt - 38, 14.0f, glm::vec4(0.95f, 0.85f, 0.3f, 1.0f));

      std::vector<const PickerEntry*> m = pickerMatches();
      float listH = listTop - yb;
      picker.scroll = std::clamp(picker.scroll - wheel * 2.0f, 0.0f, std::max(0.0f, m.size() * rowH - listH));
      if (m.empty()) {
        text(picker.entries.empty() ? "Nothing to automate: this track has no VST3 plugins"
                                    : "No parameters match", x1 + 6, listTop - 18, 13.0f, glm::vec4(0.6f, 0.6f, 0.6f, 1.0f));
        return;
      }
      int first = (int)(picker.scroll / rowH);
      for (int i = first; i < (int)m.size(); i++) {
        float top = listTop - (i * rowH - picker.scroll);
        float bottom = top - rowH;
        if (bottom < yb) break;
        if (top > listTop + 0.5f) continue;
        bool hot = hovered && hover.y <= top && hover.y > bottom && hover.x >= x1 && hover.x <= x2;
        if (hot) r.addRect(x1, bottom, x2 - x1, rowH, 0.25f, 0.25f, 0.32f);
        else if (i % 2) r.addRect(x1, bottom, x2 - x1, rowH, 0.09f, 0.09f, 0.11f);
        const PickerEntry& e = *m[i];
        const AutoLane* lane = e.plugin >= 0 || e.plugin == AUTO_TRACK_GAIN
                               ? findAutoLane(picker.track, e.plugin, e.param) : nullptr;
        bool has = lane && !lane->points.empty();
        text(e.name + (has ? "   (automated)" : ""), x1 + 10, bottom + 3, 13.0f,
             has ? glm::vec4(0.6f, 0.9f, 0.6f, 1.0f) : glm::vec4(0.9f, 0.9f, 0.9f, 1.0f));
        if (hot && pressed) {
          PickerEntry chosen = e;
          choosePickerEntry(chosen);
          return;
        }
      }
    }

    void draw(VulkanRenderer& renderer, CurrentBox& nw, Vec2 hover, int click, std::vector<char> keys, char*& jump, char*& split, int dx, int dy) {
        // ---- Layout: notes on top, then the perc strip, then the audio strip ----
        noteWindowH = nw.y2 - nw.y1;
        clampSubPanels();
        SubPanel audio, perc;
        audio.bottom = nw.y1;
        audio.top    = nw.y1 + audioPanelH;
        audio.laneH  = AUDIO_LANE_H;
        audio.scroll = &audioScroll;
        audio.lanes  = tracksOfType(TrackType::Audio);
        perc.bottom  = audio.top + SUB_DIVIDER;
        perc.top     = perc.bottom + percPanelH;
        perc.laneH   = PERC_LANE_H;
        perc.scroll  = &percScroll;
        perc.lanes   = tracksOfType(TrackType::Perc);
        float notesBottom = perc.top + SUB_DIVIDER;
        laneLabels.clear();   // the previous frame has been drawn

        // Everything below the sub-panels is the notes area: drawing is clipped to it
        Vec2 topLeft  = { nw.x1, nw.y2};
        Vec2 bottomRight = { nw.x2, notesBottom };

        printf("\nraw hover: %f, %f\n", hover.x, hover.y);

        bool hovered = hover.x > 1e-06 && hover.y > 1e-06;
        hoverRegion = !hovered                 ? Region::None
                    : hover.y >= perc.top      ? Region::Notes
                    : hover.y >= audio.top     ? Region::Perc
                    :                            Region::Audio;
        bool inNotes = hoverRegion == Region::Notes;

        // The open parameter picker takes the mouse wheel
        int pickerWheel = 0;
        if (autoMode && picker.open && inNotes) { pickerWheel = dy; dy = 0; dx = 0; }

        // Mouse wheel over a strip scrolls its lanes rather than the notes
        SubPanel* hoveredPanel = hoverRegion == Region::Perc  ? &perc
                               : hoverRegion == Region::Audio ? &audio : nullptr;
        if (hoveredPanel && dy != 0 && !containsKey(keys, '~')) {
            *hoveredPanel->scroll -= dy;
            dy = 0;
        }
        percScroll  = std::clamp(percScroll,  0.0f, perc.maxScroll());
        audioScroll = std::clamp(audioScroll, 0.0f, audio.maxScroll());

        // --- Panning with RMB drag ---
        if ((hovered && dx != 0) || (dy != 0)) {
            if (containsKey(keys, '~')) {
                // Zoom about the cursor, by a factor per notch and within
                // limits, as the strip does. (Adding the wheel delta to the
                // scale let it reach 0, which made x0 inf/NaN, and go
                // negative, which mirrored the notes so they ran backwards.)
                const Vec2 at = hovered ? hover : Vec2{(topLeft.x + bottomRight.x) / 2, (topLeft.y + bottomRight.y) / 2};
                const Vec2 w = screenToWorld(topLeft, at);
                sx = std::clamp(sx * std::pow(1.15f, (float)dx / 15.0f), 2.0f, 20000.0f);
                sy = std::clamp(sy * std::pow(1.15f, (float)dy / 15.0f), 2.0f, 20000.0f);
                x0 = w.x - (at.x - topLeft.x) / sx;
                y0 = w.y - (at.y - topLeft.y) / sy;
            } else {
                // Convert pixel delta → world delta
                x0 -= dx / sx;
                y0 -= dy / sy; // + because dragging down increases screen y but decreases world y
            }
        }

        if (hovered && click == 2 && std::abs(prevHover.x) > 1e-6) {
            Vec2 d = { hover.x - prevHover.x, hover.y - prevHover.y};
            x0 -= d.x / sx;
            if (inNotes) y0 -= d.y / sy;   // the strips only pan in time
        }

        prevHover = hover;

        if (autoMode) {
          if (hovered) {
            if (containsKey(keys, ' ')) play_triggered_from_space = true;
            if (containsKey(keys, 't')) tuner_triggered = true;
            if (containsKey(keys, 'p')) movePlayhead(beatAtX(topLeft, hover.x));
            if (containsKey(keys, 'u')) {
              float x = calc_time(beatAtX(topLeft, hover.x));
              loop_end = std::abs(loop_end - x) < 1e-6 ? -1.0f : x;
              loop_changed = true;
            }
          }
          drawAutomation(renderer, topLeft, bottomRight, hover, inNotes, click, keys, pickerWheel);
          if (gainEdit.active) drawGainBox(renderer, topLeft, bottomRight);
          drawSubPanels(renderer, perc, audio, nw.x1, nw.x2, topLeft);
          drawClips(renderer, audio, nw.x1, nw.x2, topLeft, clipSpans(), ClipSpan{}, 0.0f);
          lastClick = click;
          return;
        }
        if (swallowClick) {
          if (click == 1) click = 0;
          else swallowClick = false;
        }
        const bool clickPressed = click == 1 && lastClick != 1;
        const bool rightPressed = click == 2 && lastClick != 2;
        lastClick = click;

        // Compute visible world rect
        Vec2 wA = screenToWorld(topLeft,      topLeft);
        //Vec2 wB = screenToWorld(topLeft,      bottomRight);

        // --- Grid lines (integer beats/octaves) ---
        const float gridCol[3]   = { 0.235, 0.235, 0.235};
        const float playheadCol[3] = { 0.784, 0.08, 0.08 };
        //const float noteCol[3] = { 0.353, 0.63, 1.0 };
        //const float selCol[3] = { 1.0, 1.0, 0.2588 };
        //const float focusCol[3] = { 1.0, 0.63, 0.353 };

        // Under everything else on the canvas
        drawSpectrogramOverlay(renderer, topLeft, bottomRight);

        // Draw playhead
        Vec2 s0 = worldToScreen(topLeft, { playhead_time, wA.y });
        addCanvasRect(renderer, topLeft, bottomRight, s0.x, topLeft.y, 1, bottomRight.y - topLeft.y, playheadCol[0], playheadCol[1], playheadCol[2]);

        s0 = worldToScreen(topLeft, {0, freq_to_octave(inputFreq)});
        addCanvasRect(renderer, topLeft, bottomRight, topLeft.x, s0.y, bottomRight.x - topLeft.x, 1, gridCol[0], gridCol[1], gridCol[2]);

        // Draw loop end line
        s0 = worldToScreen(topLeft, { loop_end, wA.y });
        addCanvasRect(renderer, topLeft, bottomRight, s0.x, topLeft.y, 1, bottomRight.y - topLeft.y, gridCol[0], gridCol[1], gridCol[2]);

        // First end of a split being made with s
        if (split_start >= 0.0f) {
          s0 = worldToScreen(topLeft, { calc_time(split_start), wA.y });
          addCanvasRect(renderer, topLeft, bottomRight, s0.x, topLeft.y, 1, bottomRight.y - topLeft.y, 0.8, 0.7, 0.3);
        }

        Vec2 w = screenToWorld(topLeft, hover);
        float currentBeat = std::max(0.0f, calc_beat(w.x));
        float snappedBeat = snapToDivision(currentBeat);
        printf("topLeft.x: %f, w.x: %f, currentBeat: %f, snappedBeat: %f\n", topLeft.x, w.x, currentBeat, snappedBeat);

        float snappedTime = calc_time(snappedBeat);

        Event* currentBeatEv = beatEvents.get_first();

        while (currentBeatEv && (currentBeatEv->type != EV_NOTE_START && currentBeatEv->type != EV_BEAT && currentBeatEv->type != EV_PERC))
          currentBeatEv = next(currentBeatEv);

        Vec2 unsnappedHoverW = screenToWorld(topLeft, hover);
        hoverW = unsnappedHoverW;
        hoverW.x = snappedTime;

        if (empty)
          hoverR = {1, 1};

        Ratio focusAtCursor = {99999999, 99999999};

        // Set when the cursor snaps to a harmonic line, which runs from
        // harmT0 to harmT1 (seconds)
        bool harmHover = false;
        float harmT0 = 0.0f, harmT1 = 0.0f;

        // Scale mode: the scale's lines across the window, under the notes;
        // the cursor snaps to the nearest
        if (snap_harmonics && harmMode == HARM_SCALE) {
          Ratio nearest = drawScale(renderer, topLeft, bottomRight, unsnappedHoverW.y);
          if (inNotes && nearest.den != 0) {
            hoverR = nearest;
            harmHover = true;
            harmT0 = screenToWorld(topLeft, topLeft).x;
            harmT1 = screenToWorld(topLeft, bottomRight).x;
          }
        }

        currentEvsAtCursor.clear();
        std::vector<Event*> noteStarts;
        Event* prevEv = nullptr;
        int beatRLi = 0;
        float lastNoteEvTime = 0.0f;
        while (currentBeatEv) {
            if (currentBeatEv->type == EV_NOTE_START) {
                if (snap_harmonics && harmMode == HARM_CHORD && !noteStarts.empty() && prevEv && (int)noteStarts.size() > 1) {
                  Ratio root = drawFundamental(renderer, topLeft, bottomRight, lastNoteEvTime, currentBeatEv->time, noteStarts);
                  // Snap to harmonics
                  if (unsnappedHoverW.x > lastNoteEvTime && unsnappedHoverW.x < currentBeatEv->time) {
                    hoverR = snapRootHarmonics(unsnappedHoverW, root);
                    harmHover = root.num != 0;
                    harmT0 = lastNoteEvTime;
                    harmT1 = currentBeatEv->time;
                  }
                }
                lastNoteEvTime = currentBeatEv->time;
                noteStarts.push_back(currentBeatEv);
                if (currentBeatEv->beat < currentBeat)
                    currentEvsAtCursor.push_back(currentBeatEv);
            } else if (currentBeatEv->type == EV_NOTE_END) {
                if (snap_harmonics && harmMode == HARM_CHORD && (int)noteStarts.size() > 1 && prevEv) {
                  Ratio root = drawFundamental(renderer, topLeft, bottomRight, lastNoteEvTime, currentBeatEv->time, noteStarts);
                  printf("root ratio: %d/%d\n", root.num, root.den);
                  if (unsnappedHoverW.x > lastNoteEvTime && unsnappedHoverW.x < currentBeatEv->time) {
                    hoverR = snapRootHarmonics(unsnappedHoverW, root);
                    harmHover = root.num != 0;
                    harmT0 = lastNoteEvTime;
                    harmT1 = currentBeatEv->time;
                  }
                }
                Event* noteEv = nullptr;
                for (int i = 0; i < (int)noteStarts.size(); i++) {
                    if (noteStarts[i]->id == currentBeatEv->id) {
                        noteEv = noteStarts[i];
                        noteStarts.erase(noteStarts.begin() + i);
                        if (currentBeatEv->beat < currentBeat)
                            currentEvsAtCursor.erase(currentEvsAtCursor.begin() + i);
                        break;
                    }
                }
                lastNoteEvTime = currentBeatEv->time;
                //printf("noteEv: %d, ", noteEv != nullptr);
                // printf("value: %f, times: %f, %f!\n", noteEv->function.evaluate(b, t, 0, 0), noteEv->time, currentBeatEv->time);
                Vec2 ap = worldToScreen(topLeft, { noteEv->time, freq_to_octave(ratio_to_freq(noteEv->ratio))});
                //printf("VARLUE: %f\n", noteEv->function.evaluate(b, t, 0, 0));
                Vec2 bp = worldToScreen(topLeft, { currentBeatEv->time, freq_to_octave(ratio_to_freq(noteEv->ratio))});
                // printf("a: {%f, %f}, b: {%f, %f}\n", a.x, a.y, b.x, b.y);
                ui::Color nc = trackColor(noteEv->profile);
                if (noteEv->selected)   // yellow outline behind the note
                  addCanvasRect(renderer, topLeft, bottomRight, ap.x - 1, ap.y - 3, bp.x - ap.x + 2, 6, 1.0, 1.0, 0.26);
                addCanvasRect(renderer, topLeft, bottomRight, ap.x, ap.y - 1, bp.x - ap.x, 2, nc.r, nc.g, nc.b);
                // Its word, just above the start (or the left edge, for a note that started off screen)
                if (showWords && !noteEv->word.empty() && bp.x > topLeft.x && ap.x < bottomRight.x - 8 &&
                    ap.y + 3 > bottomRight.y && ap.y + 17 < topLeft.y) {
                  laneLabels.push_back(noteEv->word);
                  renderer.addText(laneLabels.back().c_str(), std::max(ap.x + 3, topLeft.x + 2), ap.y + 4, 13.0f,
                                   glm::vec4(0.95f, 0.95f, 0.95f, 1.0f));
                }
                // (A note's gain / velocity is shown in automation mode, under Velocity)
                if (std::abs(std::floor(noteEv->beat) - noteEv->beat) < 1e-6) {
                  // Draw rhythm line at note start
                  addCanvasRect(renderer, topLeft, bottomRight, ap.x, ap.y - 15, 1, 30, 0.47, 0.47, 0.63);
                }
                if (std::abs(std::floor(currentBeatEv->beat) - currentBeatEv->beat) < 1e-6) {
                  // Draw rhythm line at note end
                  addCanvasRect(renderer, topLeft, bottomRight, bp.x, ap.y - 15, 1, 30, 0.47, 0.47, 0.63);
                }
            } else if (currentBeatEv->type == EV_BEAT) {
              draw_rhythm_line(currentBeatEv, renderer, topLeft, bottomRight);
            }   // perc blips are drawn in the perc strip (drawSubPanels)
            if (prevEv) {
              // Catch up with regular beat lines
              for (int i = std::floor(prevEv->beat); i < std::ceil(currentBeatEv->beat) + 1; i++) {
                if (i <= beatRLi)
                  continue;
                // Draw line in the middle of the screen
                Vec2 ap = worldToScreen(topLeft, {calc_time(i), 0.0f});
                addCanvasRect(renderer, topLeft, bottomRight, ap.x, std::floor((topLeft.y + bottomRight.y) / 2) - 15, 1, 30, 0.47, 0.47, 0.63);
              }
              beatRLi = std::ceil(currentBeatEv->beat);
              //if (avoidFirst == 0)
              //  avoidFirst = 1;
            }
            prevEv = currentBeatEv;
            currentBeatEv = next(currentBeatEv);
        }

        currentBeatEv = beatEvents.get_first();
        if (currentBeatEv && currentBeatEv->type != EV_FOCUS)
          currentBeatEv = next_type(currentBeatEv, EV_FOCUS);

        while (currentBeatEv) {
          //printf("FOCUS EVENT: %f, %f, %s, %f\n", currentBeatEv->beat, currentBeatEv->time, currentBeatEv->string_expr.c_str(), currentBeatEv->function.evaluate(b, t, 0, 0));
          currentBeatEv = next_type(currentBeatEv, EV_FOCUS);
        }

        currentBeatEv = beatEvents.get_first();

        if (currentBeatEv && currentBeatEv->type != EV_FOCUS)
          currentBeatEv = next_type(currentBeatEv, EV_FOCUS);

        // Draw foci and related harmonics, snap to focus
        while (currentBeatEv) {
          // for each focus event
          printf("currentFocus: %f, %d/%d\n", currentBeatEv->beat, currentBeatEv->ratio.num, currentBeatEv->ratio.den);
          if (prevEv && !(prevEv->ratio.num == 0 && prevEv->ratio.den == 0)) {
            // foci at 0 represent a break -> no drawing or snapping

            // Draw focus line from previous to current focus draw_events
            Vec2 ap = worldToScreen(topLeft, { prevEv->time, ratio_to_octave(prevEv->ratio) });
            Vec2 bp = worldToScreen(topLeft, { currentBeatEv->time, ratio_to_octave(prevEv->ratio) });
            addCanvasRect(renderer, topLeft, bottomRight, ap.x, ap.y - 1, bp.x - ap.x, 2, 1.0, 0.63, 0.353);

            if (snap_harmonics && harmMode == HARM_FOCI) {
              // Draw harmonics of focus and snap if hovered within
              // To not draw out of the canvas
              Vec2 bottom = screenToWorld(topLeft, bottomRight);
              Vec2 top = screenToWorld(topLeft, topLeft);

              Ratio current = prevEv->ratio;
              while (ratio_to_octave(current) > bottom.y)
                current = divideR(current, {2, 1});

              Ratio closest = {999999999,1};
              bool hoveredWithin = unsnappedHoverW.x >= prevEv->time && \
                               unsnappedHoverW.x < currentBeatEv->time;
              // Inverse intervals fall from `current`, so go one octave further up
              while (ratio_to_octave(current) < top.y + (inverseHarmony ? 1.0f : 0.0f)) {
                uint32_t hRange = std::pow(2, std::atoi(g_settings.harmRange.c_str()));
                std::vector<uint32_t> altHRange = extractARange(g_settings.altHarmRange.data());
                float r = 0.73;
                float g = 0.45882;
                float b = 0.807;
                for (uint32_t i = hRange; i < hRange * 2; i++) {
                  // Up: i/hRange (9/8, 5/4, ...). Inverse: hRange/i (8/9, 4/5, ...)
                  Ratio interval = inverseHarmony ? Ratio{hRange, i} : Ratio{i, hRange};
                  Ratio currentAdded = multiplyR(current, interval);
                  if (ratio_to_octave(currentAdded) > top.y) {
                    if (inverseHarmony) continue;   // inverse ones fall as i grows
                    break;
                  } else if (ratio_to_octave(currentAdded) < bottom.y) {
                    if (inverseHarmony) break;
                    continue;
                  }
                  Ratio diff = subtractR(currentAdded, prevEv->ratio);
                  if (prevEv->ratio.eval() > currentAdded.eval())
                    diff = subtractR(prevEv->ratio, currentAdded);
                  //printf("currentAdded: %d/%d, prevEv: %d/%d\n", currentAdded.num, currentAdded.den, prevEv->ratio.num, prevEv->ratio.den);
                  if (diff.num != 0) {
                    Vec2 ap = worldToScreen(topLeft, { prevEv->time, ratio_to_octave(currentAdded)});
                    Vec2 bp = worldToScreen(topLeft, { currentBeatEv->time, ratio_to_octave(currentAdded)});
                    Ratio simpInterval = simplifyR(interval);
                    int factor = std::log2(inverseHarmony ? simpInterval.num : simpInterval.den);
                    float cr = r * factor;
                    cr = cr - std::floor(cr);
                    float cg = g * factor;
                    cg = cg - std::floor(cg);
                    addCanvasRect(renderer, topLeft, bottomRight, ap.x, ap.y, bp.x - ap.x, 1, cr, cg, 0.807);
                  }
                  if (hoveredWithin && \
                      std::abs(unsnappedHoverW.y - ratio_to_octave(currentAdded)) < std::abs(unsnappedHoverW.y - ratio_to_octave(closest))) {
                    closest = currentAdded;
                  }
                }
                for (int i = 0; i < (int)altHRange.size(); i++) {
                  Ratio interval = {altHRange[i] + 1, altHRange[i]};
                  while (interval.num < interval.den * 2) {
                    uint32_t simpDen = simplifyR(interval).den;
                    if (simpDen != interval.den) {
                      bool match = false;
                      if (isPow2(simpDen) && simpDen <= hRange)
                        match = true;
                      for (int j = 0; j < i; j++) {
                        if (altHRange[j] == simpDen)
                          match = true;
                      }
                      if (match) {
                        interval.num++;
                        continue;
                      }
                    }
                    Ratio step = inverseHarmony ? Ratio{interval.den, interval.num} : interval;
                    Ratio currentAdded = multiplyR(current, step);
                    if (ratio_to_octave(currentAdded) > top.y) {
                      if (!inverseHarmony) break;
                      interval.num++;
                      continue;
                    } else if (ratio_to_octave(currentAdded) < bottom.y) {
                      if (inverseHarmony) break;
                      interval.num++;
                      continue;
                    }
                    Ratio diff = subtractR(currentAdded, prevEv->ratio);
                    if (diff.num != 0) {
                      Vec2 ap = worldToScreen(topLeft, { prevEv->time, ratio_to_octave(currentAdded)});
                      Vec2 bp = worldToScreen(topLeft, { currentBeatEv->time, ratio_to_octave(currentAdded)});
                      float cr = r * altHRange[i];
                      cr = cr - std::floor(cr);
                      float cb = b * altHRange[i];
                      cb = cb - std::floor(cb);
                      addCanvasRect(renderer, topLeft, bottomRight, ap.x, ap.y, bp.x - ap.x, 1, cr, g, cb);
                    }
                    if (hoveredWithin && \
                        std::abs(unsnappedHoverW.y - ratio_to_octave(currentAdded)) < std::abs(unsnappedHoverW.y - ratio_to_octave(closest))) {
                      closest = currentAdded;
                    }
                    interval.num++;
                  }
                }
                current = simplifyR(multiplyR(current, {2, 1}));
              }
              if (hoveredWithin && closest.num != 999999999) {
                focusAtCursor = prevEv->ratio;
                hoverR = closest;
                harmHover = true;
                harmT0 = prevEv->time;
                harmT1 = currentBeatEv->time;
                Ratio simpRat = closest;
                if (simpRat.num > simpRat.den) {
                  while (simpRat.num % 2 == 0 && simpRat.num > simpRat.den * 2) {
                    simpRat.num /= 2;
                  }
                } else {
                  while (simpRat.den % 2 == 0 && simpRat.den > simpRat.num * 2) {
                    simpRat.den /= 2;
                  }
                }
                sprintf(measureText, "%d/%d (%d/%d)", closest.num, closest.den, simpRat.num, simpRat.den);
                renderer.addText(measureText, bottomRight.x - 150, bottomRight.y + 3, 15.0f, glm::vec4(1.0f, 1.0f, 1.0f, 1.0f));
              }
            }
          } else {
            // TODO: handle non-constant draw_events
          }
          prevEv = currentBeatEv;
          currentBeatEv = next_type(currentBeatEv, EV_FOCUS);
        }

        // draw_events(events.root, renderer, topLeft, bottomRight {snappedBeat, w.y});

        // Hover snapped position (for preview dot / rubber band)
        if (hovered) {
            Vec2 w = unsnappedHoverW;
            printf("w.y: %f, hover: %f\n", w.y, hover.y);
            // w.x = snap_split(w.x);
            w.x = snappedTime;
            if (snap_to_grid) {
                w.y = snap(w.y, snap_y);
            } else if (snap_harmonics) {
              if (harmMode == HARM_FOCI) {
              }
              else {
                // Snap to fundamental's harmonics
              }
            }
        }

        // Key handling (P to change playhead position, L to change note length, D to delete a note, F to change the note's frequency)
        if (hovered) {
            if (containsKey(keys, 't'))
              tuner_triggered = true;
            if (containsKey(keys, 'p'))
                movePlayhead(currentBeat);
            if (containsKey(keys, 'u')) {
              // Set loop limit
              if (std::abs(loop_end - hoverW.x) < 1e-6)
                loop_end = -1.0f;
              else
                loop_end = hoverW.x;
              loop_changed = true;
            }
            if (containsKey(keys, 'h')) {
                harmMode = (HarmMode)((harmMode + 1) % 3);
                scaleRoot = {1, 1};
            }
            if (containsKey(keys, '-')) {
                if (harmMode == HARM_SCALE) scaleMinor = !scaleMinor;
                else inverseHarmony = !inverseHarmony;
            }
            if (containsKey(keys, 's')) {
              // First press marks one end, second press splits the span
              // between the two into `split` equal divisions
              if (split_start < 0.0f)
                split_start = snappedBeat;
              else {
                pushUndo();
                insertSplit(split_start, snappedBeat, std::atoi(split));
                split_start = -1.0f;
              }
            }
            if (containsKey(keys, 'x')) {
              // Remove the rhythm split under the cursor
              Event* beatEv = findBeatEv(beatEvents.root, snappedBeat);
              if (beatEv) {
                pushUndo();
                beatEvents.remove_event(beatEv);
              }
            }
            if (containsKey(keys, ' '))
                play_triggered_from_space = true;
            if (containsKey(keys, 'v') && !clipboard.empty()) {
                pushUndo();
                pasteNotes(snappedBeat);
            }
            if (containsKey(keys, 'r')) {
                // Remove the selected notes and blips
                std::vector<Event*> notes = selectedNotes();
                std::vector<Event*> blips = selectedBlips();
                if (!notes.empty() || !blips.empty()) {
                  pushUndo();
                  deleteNotes(notes);
                  deleteBlips(blips);
                }
            }
        }

        // Closest note (note keys) when over the notes, and the blip at the
        // hovered beat in the hovered lane when over the perc strip. Kept
        // apart because the note keys below assume a note: a ratio, a
        // matching NOTE_END, ...
        Event* closest = nullptr;
        Event* closestBlip = nullptr;
        int hoverPercTrack = -1;   // perc track of the lane under the cursor
        if (hoverRegion == Region::Perc && perc.laneAt(hover.y) >= 0) {
          hoverPercTrack = perc.lanes[perc.laneAt(hover.y)];
          Event* e = beatEvents.get_first();
          if (e && e->type != EV_PERC)
            e = next_type(e, EV_PERC);
          while (e) {
            if (e->profile == hoverPercTrack && std::abs(e->beat - snappedBeat) < 1e-6) {
              closestBlip = e;
              break;
            }
            e = next_type(e, EV_PERC);
          }
        } else if (inNotes && (int)currentEvsAtCursor.size() > 0) {
          float dist = 999999999999.0f;
          b = currentBeat;
          for (int i = 0; i < (int)currentEvsAtCursor.size(); i++) {
              if (std::abs(ratio_to_octave(currentEvsAtCursor[i]->ratio) - hoverW.y) < dist) {
                  dist = std::abs(ratio_to_octave(currentEvsAtCursor[i]->ratio) - hoverW.y);
                  closest = currentEvsAtCursor[i];
              }
          }
        }

        // d over a blip deletes it
        if (hovered && closestBlip && containsKey(keys, 'd')) {
          pushUndo();
          beatEvents.remove_event(closestBlip);
          closestBlip = nullptr;
        }

        // Clip under the cursor in the audio strip: l trims its nearer edge,
        // m moves it, d deletes it
        std::vector<ClipSpan> spans = clipSpans();
        ClipSpan hoverClip;
        if (hoverRegion == Region::Audio && clipEdit.mode == CLIP_NONE) {
          int k = audio.laneAt(hover.y);
          bool inLane = k >= 0 && hover.y <= audio.laneTop(k) && hover.y > audio.laneTop(k) - AUDIO_LANE_H;
          for (const ClipSpan& sp : spans) {
            if (inLane && sp.start->profile == audio.lanes[k] &&
                unsnappedHoverW.x >= sp.start->time && unsnappedHoverW.x <= sp.end->time) {
              hoverClip = sp;
              break;
            }
          }
        }
        if (hoverClip.start) {
          if (containsKey(keys, 'l')) {
            bool nearStart = std::abs(unsnappedHoverW.x - hoverClip.start->time) <
                             std::abs(unsnappedHoverW.x - hoverClip.end->time);
            clipEdit = {nearStart ? CLIP_TRIM_START : CLIP_TRIM_END, hoverClip, 0.0f};
          } else if (containsKey(keys, 'm')) {
            clipEdit = {CLIP_MOVE, hoverClip, snappedBeat - hoverClip.start->beat};
          } else if (containsKey(keys, 'd')) {
            pushUndo();
            beatEvents.remove_event(hoverClip.start);
            beatEvents.remove_event(hoverClip.end);
            spans = clipSpans();
            hoverClip = {};
          } else if (containsKey(keys, 'o')) {
            toggleSpectrogram(hoverClip);
          }
        } else if (hovered && containsKey(keys, 'o') && spectro.track >= 0) {
          hideSpectrogram();
        }

        // What e would pick under the cursor: the harmonic line it snapped
        // to, if that's nearer than the closest note, else the closest note
        MeasurePoint hoverMark;
        if (inNotes) {
          float y = unsnappedHoverW.y;
          if (harmHover && hoverR.den != 0 &&
              (!closest || std::abs(y - ratio_to_octave(hoverR)) < std::abs(y - ratio_to_octave(closest->ratio)))) {
            hoverMark.harmonic = true;
            hoverMark.ratio = hoverR;
            hoverMark.time = hoverW.x;
            hoverMark.t0 = harmT0;
            hoverMark.t1 = harmT1;
          } else {
            hoverMark.note = closest;
          }
        }

        if (containsKey(keys, 'e') && hoverMark.valid()) {
          if (selectFirst) {
            select1 = hoverMark;
            select2 = {};
          } else {
            select2 = hoverMark;
          }
          selectFirst = !selectFirst;
        }

        // Interval between the points picked with e. Between the first and
        // second press it's measured against whatever is under the cursor.
        // Harmonic ends are highlighted orange, as is the reading when one
        // of its ends is a harmonic.
        const glm::vec4 measureOrange(1.0f, 0.55f, 0.1f, 1.0f);
        auto highlightHarmonic = [&](const MeasurePoint& m) {
          if (!m.harmonic) return;
          float oct = ratio_to_octave(m.ratio);
          Vec2 ap = worldToScreen(topLeft, {m.t0, oct});
          Vec2 bp = worldToScreen(topLeft, {m.t1, oct});
          addCanvasRect(renderer, topLeft, bottomRight, ap.x, ap.y - 1, bp.x - ap.x, 3,
                        measureOrange.r, measureOrange.g, measureOrange.b);
        };
        const MeasurePoint& compareTo = selectFirst ? select2 : hoverMark;
        if (select1.valid() && compareTo.valid()) {
          highlightHarmonic(select1);
          highlightHarmonic(compareTo);
          Ratio rat = simplifyR(divideR(compareTo.r(), select1.r()));
          Ratio simpRat = rat;
          if (simpRat.num > simpRat.den) {
            while (simpRat.num % 2 == 0 && simpRat.num > simpRat.den * 2) {
              simpRat.num /= 2;
            }
          } else {
            while (simpRat.den % 2 == 0 && simpRat.den > simpRat.num * 2) {
              simpRat.den /= 2;
            }
          }
          sprintf(compareText, "%d/%d (%d/%d)", rat.num, rat.den, simpRat.num, simpRat.den);
          bool viaHarmonic = select1.harmonic || compareTo.harmonic;
          renderer.addText(compareText, bottomRight.x - 150, bottomRight.y + 21, 15.0f,
                           viaHarmonic ? measureOrange : glm::vec4(1.0f, 1.0f, 0.6f, 1.0f));
        }
        if (!selectFirst && select1.valid()) {   // mark the first point while choosing the second
          Vec2 p = worldToScreen(topLeft, {select1.x(), ratio_to_octave(select1.r())});
          if (p.x >= topLeft.x && p.x <= bottomRight.x && p.y >= bottomRight.y && p.y <= topLeft.y) {
            if (select1.harmonic) renderer.addCircle(p.x, p.y, 4.0f, measureOrange.r, measureOrange.g, measureOrange.b);
            else                  renderer.addCircle(p.x, p.y, 4.0f, 1.0f, 1.0f, 0.6f);
          }
        }

        // c copies the selected notes and blips (or the closest note / the
        // hovered blip if nothing is selected); g opens the gain box for the
        // notes
        if (hovered && containsKey(keys, 'c')) {
          std::vector<Event*> evs = selectedEvents();
          if (evs.empty() && closest) evs.push_back(closest);
          if (evs.empty() && closestBlip) evs.push_back(closestBlip);
          copyNotes(evs);
        }
        // w opens the word box for the closest note
        if (hovered && containsKey(keys, 'w') && closest) startWordEdit(closest);
        if (hovered && containsKey(keys, 'g')) {
          std::vector<Event*> notes = selectedNotes();
          if (notes.empty() && closest) notes.push_back(closest);
          startGainEdit(notes);
        }

        // m picks up the selected notes and blips (or the closest note / the
        // hovered blip) to move them in time; a click puts them down
        if (hovered && (inNotes || hoverRegion == Region::Perc) && containsKey(keys, 'm') &&
            !moveSel.active && !placing && !dragging && !box.active) {
          std::vector<Event*> evs = selectedEvents();
          if (evs.empty() && closest) evs.push_back(closest);
          if (evs.empty() && closestBlip) evs.push_back(closestBlip);
          if (!evs.empty()) moveSel = {true, snappedBeat, evs};
        }
        if (moveSel.active) {
          auto& v = moveSel.starts;
          v.erase(std::remove_if(v.begin(), v.end(), [&](Event* e) { return !hasEvent(e); }), v.end());
          if (v.empty()) moveSel = {};
        }
        if (moveSel.active) {
          float earliest = moveSel.starts[0]->beat;
          for (Event* s : moveSel.starts) earliest = std::min(earliest, s->beat);
          float delta = std::max(snappedBeat - moveSel.anchorBeat, -earliest);   // not before 0
          moveDelta = delta;
          // Where they'd land, drawn over everything
          for (Event* s : moveSel.starts) {
            if (s->type == EV_PERC) continue;   // drawn after the perc strip
            Event* end = noteEndOf(s);
            if (!end) continue;
            float oct = ratio_to_octave(s->ratio);
            Vec2 ap = worldToScreen(topLeft, {calc_time(s->beat + delta), oct});
            Vec2 bp = worldToScreen(topLeft, {calc_time(end->beat + delta), oct});
            addCanvasRect(renderer, topLeft, bottomRight, ap.x, ap.y - 2, bp.x - ap.x, 4, 0.9f, 0.9f, 0.9f);
          }
          renderer.addText("Moving: click to put down, Esc to cancel", topLeft.x + 3, topLeft.y - 32, 13.0f,
                           glm::vec4(0.9f, 0.9f, 0.9f, 1.0f));
          if (hovered && clickPressed) {
            pushUndo();
            moveNotes(moveSel.starts, delta);
            moveSel = {};
            click = 0;
            swallowClick = true;   // holding the button mustn't start a note
            closest = nullptr;     // may have been moved
          }
        }

        // Draw origin line
        if (closest && closest->origin) {
          Vec2 ap = worldToScreen(topLeft, { closest->time, ratio_to_octave(closest->ratio)});
          Vec2 bp = worldToScreen(topLeft, { closest->time + 2, ratio_to_octave(closest->origin->ratio)});
          addCanvasRect(renderer, topLeft, bottomRight, ap.x, ap.y, 2, bp.y - ap.y, 0.2235, 0.729, 0.196);
          Ratio rat = simplifyR(divideR(closest->ratio, closest->origin->ratio));
          Ratio simpRat = rat;
          if (simpRat.num > simpRat.den) {
            while (simpRat.num % 2 == 0 && simpRat.num > simpRat.den * 2) {
              simpRat.num /= 2;
            }
          } else {
            while (simpRat.den % 2 == 0 && simpRat.den > simpRat.num * 2) {
              simpRat.den /= 2;
            }
          }
          sprintf(originText, "%d/%d (%d/%d)", rat.num, rat.den, simpRat.num, simpRat.den);
          renderer.addText(originText, topLeft.x + 3, bottomRight.y + 3, 15.0f, glm::vec4(1.0f, 1.0f, 1.0f, 1.0f));
        }

        if (hovered && (int)keys.size() != 0 && closest) {
          char closestString[20];
          strcpy(closestString, closest->string_expr.c_str());
          printf("closest: %f, %d, %s\n", closest->beat, closest->id, closestString);

          int number = numberContained(keys);
          int target = number == -1 ? -1 : hotkeyTrack('0' + number);

          if (target != -1 && target < (int)g_tracks.size() && g_tracks[target].type == TrackType::Standard &&
              closest->profile != target) {
            pushUndo();
            closest->profile = target;
            // ...and its end, so the two stay on the same track
            for (Event* e = next(closest); e; e = next(e))
              if (e->type == EV_NOTE_END && e->id == closest->id) { e->profile = target; break; }
          }

            if (containsKey(keys, 'q')) {
              beatEvents.inorder();
            }

            if (containsKey(keys, 'a')) {
              closest->selected = !closest->selected;
            }

            if (containsKey(keys, 'j')) {
              // Jump the note's pitch by the Jump size ("3/2", or "2" for 2/1). An
              // empty or broken one used to read as 0/0 and leave a silent,
              // invisible note behind.
              Ratio by;
              if (!parseJump(jump, by)) {
                notice = "j: set Jump size first (e.g. 3/2)";
              } else {
                pushUndo();
                closest->ratio = simplifyR(multiplyR(by, closest->ratio));
              }
            }

            if (containsKey(keys, 'd') || containsKey(keys, 'f') || \
                  containsKey(keys, 'l')) {
                pushUndo();   // for f / l: undo puts the note back where it was
                // Delete the note because it will be replaced
                beatEvents.inorder();
                Event* noteEnd = next(closest);
                while (noteEnd && closest && noteEnd->id != closest->id) {
                    noteEnd = next(noteEnd);
                }
                // Delete any foci that were on this note
                Event* current = beatEvents.get_first();
                Event* previous = nullptr;
                if (current && current->type != EV_FOCUS)
                  current = next_type(current, EV_FOCUS);
                while (current) {
                  // The next focus, found before this one may be taken out of
                  // the tree (stepping on from a removed event follows stale links)
                  Event* following = next_type(current, EV_FOCUS);
                  bool deleted = false;
                  // We can do this because a focus' string_expr is always
                  // copied from the note that was right clicked on
                  if (current->ratio.num == closest->ratio.num && current->ratio.den == closest->ratio.den) {
                    if (previous && !(previous->ratio.num == 0 && previous->ratio.den == 0)) {
                      current->ratio = {0, 0};
                    } else {
                      beatEvents.remove_event(current);
                      deleted = true;
                    }
                  }
                  if (!deleted)
                    previous = current;
                  current = following;
                }

                if (!containsKey(keys, 'd')) {
                  heldProfile = closest->profile;
                  heldGainDb = closest->gainDb;
                  heldWord = closest->word;
                }
                if (containsKey(keys, 'l')) {
                  placing = true;
                  if (std::abs(hoverW.x - closest->time) < std::abs(hoverW.x - noteEnd->time)) {
                    anchorW.x = noteEnd->time;
                    b = noteEnd->beat;
                    anchorR = closest->ratio;
                    strcpy(anchorExpr, closestString);
                    anchorBeat = noteEnd->beat;
                    anchorBeatExact= noteEnd->beat;
                  } else {
                    anchorW.x = closest->time;
                    b = closest->beat;
                    anchorR = closest->ratio;
                    strcpy(anchorExpr, closestString);
                    anchorBeat = closest->beat;
                    anchorBeatExact= closest->beat;
                  }
                } else if (containsKey(keys, 'f')) {
                  currently_dragged.x = closest->beat;
                  currently_dragged.y = noteEnd->beat;
                  dragging = true;
                }
                beatEvents.remove_event(closest);
                beatEvents.remove_event(noteEnd);
                //beatEvents.remove_event(current);
                beatEvents.inorder();
                if (containsKey(keys, 'd')) {
                  forgetEvents({closest, noteEnd});
                } else {   // f / l put the note back as a new event
                  if (select1.note == closest) { select1 = {}; selectFirst = true; }
                  if (select2.note == closest) select2 = {};
                }
            }
        }

        // TODO: Convert time to beats by using tempo events.

        // Canvas axes are time (seconds), frequency (octaves)
        // Beat divisions are stored in units of beats
        // Notes are stored in units of beats
        // Tempo changes are stored in units of seconds
        // Have to constantly convert world x coordinate into beats for hover snap, should be a relatively simple calculation

        // Scale mode: right-clicking a note makes it the scale's 1 (instead of a focus)
        if (harmMode == HARM_SCALE && inNotes && rightPressed && closest) {
          Ratio r = simplifyR(closest->ratio);
          while (r.eval() >= 2.0f) r = multiplyR(r, {1, 2});
          while (r.eval() < 1.0f)  r = multiplyR(r, {2, 1});
          scaleRoot = r;
        }

        if (harmMode != HARM_SCALE && inNotes && click == 2 && !placing && (int)currentEvsAtCursor.size() > 0) {
            pushUndo();
            float dist = 999999999999.0f;
            b = currentBeat;
            Event* closest;
            for (int i = 0; i < (int)currentEvsAtCursor.size(); i++) {
                if (std::abs(ratio_to_octave(currentEvsAtCursor[i]->ratio) - hoverW.y) < dist) {
                    dist = std::abs(ratio_to_octave(currentEvsAtCursor[i]->ratio) - hoverW.y);
                    closest = currentEvsAtCursor[i];
                }
            }

            printf("closest beat: %f\n", closest->beat);

            Event* closestOff = next(closest);
            while (!(closestOff->type == EV_NOTE_END && closestOff->id == closest->id))
                closestOff = next(closestOff);

            printf("closestOff->beat: %f\n", closestOff->beat);

            int insert = 0;
            int fociLength = 0; // This is i
            bool focus_after = true;
            bool focus_before = true;
            std::vector<Event> newFoci;
            Event* insertEv = nullptr;
            Event* currentFocus = beatEvents.get_first();
            if (currentFocus && currentFocus->type != EV_FOCUS)
              currentFocus = next_type(currentFocus, EV_FOCUS);
            Event* prev = nullptr;
            Event* prevPrev = nullptr;
            while (currentFocus) {
                if (currentFocus->beat > currentBeat && !insertEv) {
                    // This index is the next focus change after the click point
                    insert = fociLength;
                    insertEv = currentFocus;
                    if (currentFocus->ratio.num == 0 && currentFocus->ratio.den == 0)
                        focus_after = false;
                    if (fociLength <= 1 || (prevPrev && prevPrev->ratio.num == 0 && prevPrev->ratio.den == 0))
                        focus_before = false;
                } else if (!next_type(currentFocus, EV_FOCUS) && !insertEv) {
                    insert = fociLength + 1;
                    focus_after = false;
                }
                if (!insertEv) {
                    prevPrev = prev;
                    prev = currentFocus;
                }
                fociLength++;
                currentFocus = next_type(currentFocus, EV_FOCUS);
            }
            printf("fociLength: %d insert: %d\n", fociLength, insert);
            // printf("insert: %d\n", insert);
            // printf("focus_before: %d, focus_after: %d\n", focus_before, focus_after);
            std::fflush(stdout);
            bool removePrevious = false;
            bool removeNext = false;
            Event* start = new Event(0.0f, EV_FOCUS, {0, 0});
            Event* end = new Event(0.0f, EV_FOCUS, {0, 0});

            /*if (prevPrev && prevPrev->isConstant())
                printf("prevPrev: %f, %f\n", prevPrev->beat, prevPrev->function.evaluate(b, t, 0, 0));
            if (prev && prev->isConstant())
                printf("prev: %f, %f\n", prev->beat, prev->function.evaluate(b, t, 0, 0));
            if (insertEv && insertEv->isConstant())
                printf("current: %f, %f\n", insertEv->beat, insertEv->function.evaluate(b, t, 0, 0));*/

            bool no_prev_or_closest_starts_after_prev = !prev || closest->beat > prev->beat;
            bool no_foci_or_after_foci_or_closest_ends_before_next = fociLength == 0 || insert == fociLength || (insertEv && closestOff->beat < insertEv->beat);

            bool closest_starts_at_prev = insert > 0 && prev && std::abs(closest->beat - prev->beat) < 1e-6;
            bool closest_ends_at_next_type_change = insert > 0 && insert <= fociLength - 1 && std::abs(closestOff->beat - insertEv->beat) < 1e-6;

            printf("npcsap: %d, cebnfc: %d, csap: %d, ceantc: %d, fb: %d, fa: %d\n", no_prev_or_closest_starts_after_prev, no_foci_or_after_foci_or_closest_ends_before_next, closest_starts_at_prev, closest_ends_at_next_type_change, focus_before, focus_after);

            Ratio prevRat;
            if (prev)
              prevRat = prev->ratio;
            if (no_prev_or_closest_starts_after_prev) {
                printf("A");
                start->beat = closest->beat;
                start->time = calc_time(start->beat);
                start->ratio = closest->ratio;
            } else if (closest_starts_at_prev) {
                printf("B");
                prev->ratio = closest->ratio;
            } else if (!focus_before) { // From here onwards we will not extend to the start of closest
                if (insert > 1 && closest->beat < prevPrev->beat) {
                    // Change insert - 2 to be the current frequency instead of zero, then delete insert - 1
                    prevPrev->ratio = closest->ratio;
                    removePrevious = true;
                } else {
                    prev->beat = closest->beat;
                    prev->time = calc_time(prev->beat);
                    prev->ratio = closest->ratio;
                }
            } else { // focus_before is true
                if (prevPrev && !(closest->ratio.num == 0 && closest->ratio.den == 0) && !(prevPrev->ratio.num == 0 && prevPrev->ratio.den == 0) && !(prevPrev->ratio.num == closest->ratio.num && prevPrev->ratio.den == closest->ratio.den)) {
                    prev->ratio = closest->ratio;
                } else {
                    printf("IT\n");
                    removePrevious = true;
                }
            }

            if (no_foci_or_after_foci_or_closest_ends_before_next) {
                printf("C");
                end->beat = closestOff->beat;
                end->time = calc_time(end->beat);
                if (insert > 0 && prev) {
                    end->ratio = prevRat;
                }
            } else if (closest_ends_at_next_type_change) {
                printf("D");
            } else if (!focus_after) {
                // Still must check if the one after the next happens before the end of the note
                if (next_type(insertEv, EV_FOCUS) && next_type(insertEv, EV_FOCUS)->beat < closestOff->beat) {
                    removeNext = true;
                } else {
                    insertEv->beat = closestOff->beat;
                    insertEv->time = calc_time(insertEv->beat);
                    insertEv->ratio = {0, 0};
                }
            } else {
                if (insertEv) {
                    if (removePrevious && prevPrev) {
                        currentFocus = prevPrev;
                    } else if (no_prev_or_closest_starts_after_prev) {
                        currentFocus = start;
                    } else {
                        currentFocus = prev;
                    }
                    if (!(currentFocus->ratio.num == 0 && currentFocus->ratio.den == 0) && !(insertEv->ratio.num == 0 && insertEv->ratio.den == 0) && !(insertEv->ratio.num == currentFocus->ratio.num && insertEv->ratio.den == currentFocus->ratio.den)) {
                        removeNext = true;
                    }
                }
            }

            bool focus_exists = insert > 0 && (!prev || (start->beat == prev->beat && start->ratio.eval() - prev->ratio.eval() < 1e-6)) && end->beat == currentFocus->beat && end->ratio.eval() - currentFocus->ratio.eval() < 1e-6;
            // printf("start: (%f, %f), end: (%f, %f)\n", start.time, start.octave, end.time, end.octave));
            if (!focus_exists) {
                if (removePrevious)
                    beatEvents.remove_event(prev);
                if (removeNext)
                    beatEvents.remove_event(insertEv);

                if (no_prev_or_closest_starts_after_prev && no_foci_or_after_foci_or_closest_ends_before_next) {
                    printf("foci start: %s, end: %s\n", start->string_expr.c_str(), end->string_expr.c_str());
                    beatEvents.insert(start);
                    start->time = calc_time(start->beat);
                    beatEvents.insert(end);
                    end->time = calc_time(end->beat);
                } else if (no_prev_or_closest_starts_after_prev) {
                    beatEvents.insert(start);
                    start->time = calc_time(start->beat);
                } else if (no_foci_or_after_foci_or_closest_ends_before_next) {
                    beatEvents.insert(end);
                    end->time = calc_time(end->beat);
                }
            }
        }

        // Rubber-band preview (after first click)
        if (placing && hovered) {
            float x0w = anchorW.x;
            float x1w = hoverW.x;
            float y   = ratio_to_octave(anchorR); // octave fixed from first click
            Vec2 a = worldToScreen(topLeft, { x0w, y });
            Vec2 b = worldToScreen(topLeft, { x1w, y });

            // addCanvasRect(renderer, topLeft, bottomRight, {a.x, a.y}, {b.x, a.y}, noteCol);
            Vec2 rmin{ std::min(a.x,b.x), std::min(a.y,b.y) };
            Vec2 rmax{ std::max(a.x,b.x), std::max(a.y,b.y) };
            // printf("preview: (%f, %f, %f, %f)\n", rmin.x, rmin.y, rmax.x - rmin.x, rmax.y - rmin.y);
            ui::Color nc = trackColor(heldProfile >= 0 ? heldProfile : noteTargetTrack());
            addCanvasRect(renderer, topLeft, bottomRight, rmin.x, rmin.y, rmax.x - rmin.x, 2, nc.r, nc.g, nc.b);
            // dl->AddRect(rmin, rmax, IM_COL32(80,80,200,180), 6.0f, 0, 2.0f);
        }

        // Light-red preview dot (when Snap is on and hovered)
        if ((snap_to_grid || snap_harmonics) && inNotes) {
            Vec2 pos = {hoverW.x, ratio_to_octave(hoverR)};
            printf("pos: %f, %f\n", pos.x, pos.y);
            Vec2 sd = worldToScreen(topLeft, pos);
            renderer.addCircle(sd.x, sd.y, 5.0f, 0.8f, 0.2f, 0.2f);
            if (dragging) {
                float y   = ratio_to_octave(hoverR);
                // rectangle from (x0w,y±h/2) to (x1w,y±h/2); choose fixed height (e.g., 0.6 octave)
                float halfH = 1.0/24.0;
                Vec2 a = worldToScreen(topLeft, { calc_time(currently_dragged.x), y + halfH });
                Vec2 b = worldToScreen(topLeft, { calc_time(currently_dragged.y), y - halfH });
                // ensure correct corners
                Vec2 rmin{ std::min(a.x,b.x), std::min(a.y,b.y) };
                Vec2 rmax{ std::max(a.x,b.x), std::max(a.y,b.y) };
                addCanvasRect(renderer, topLeft, bottomRight, rmin.x, rmin.y, rmax.x - rmin.x, rmax.y - rmin.y, 0.35, 0.63, 1.0);
                addCanvasRect(renderer, topLeft, bottomRight, rmin.x, rmin.y, rmax.x - rmin.x, rmax.y - rmin.y, 0.12, 0.24, 0.39);
            }
        }

        // Shift + left-drag in the notes or the perc strip draws a box; on
        // release the notes / blips in it are added to the selection
        bool overPercLane = hoverRegion == Region::Perc && hoverPercTrack >= 0;
        if (!box.active && clickPressed && hovered && (inNotes || overPercLane) && (SDL_GetModState() & KMOD_SHIFT) &&
            !placing && !dragging && !moveSel.active && clipEdit.mode == CLIP_NONE) {
          box = {true, unsnappedHoverW, unsnappedHoverW};
          if (overPercLane) {
            box.perc = true;
            box.laneA = box.laneB = perc.laneAt(hover.y);
          }
        }
        if (box.active && box.perc && box.laneB >= (int)perc.lanes.size()) box = {};   // a perc track went
        if (box.active) {
          if (hovered && !box.perc && inNotes) box.b = unsnappedHoverW;
          if (hovered && box.perc) {
            box.b = unsnappedHoverW;
            if (perc.laneAt(hover.y) >= 0) box.laneB = perc.laneAt(hover.y);
          }
          // Screen rect: in the perc strip, whole lanes
          Vec2 a = worldToScreen(topLeft, box.a), b = worldToScreen(topLeft, box.b);
          float x0 = std::min(a.x, b.x), x1 = std::max(a.x, b.x);
          float y0 = std::min(a.y, b.y), y1 = std::max(a.y, b.y);
          int k0 = std::min(box.laneA, box.laneB), k1 = std::max(box.laneA, box.laneB);
          if (box.perc) {
            y1 = std::min(perc.laneTop(k0), perc.top);
            y0 = std::max(perc.laneTop(k1) - PERC_LANE_H, perc.bottom);
          }
          if (click == 1) {
            const float c[3] = {0.55f, 0.75f, 1.0f};
            addCanvasRect(renderer, topLeft, bottomRight, x0, y0, x1 - x0, 1, c[0], c[1], c[2]);
            addCanvasRect(renderer, topLeft, bottomRight, x0, y1, x1 - x0, 1, c[0], c[1], c[2]);
            addCanvasRect(renderer, topLeft, bottomRight, x0, y0, 1, y1 - y0, c[0], c[1], c[2]);
            addCanvasRect(renderer, topLeft, bottomRight, x1, y0, 1, y1 - y0, c[0], c[1], c[2]);
          } else if (box.perc) {
            // A blip is drawn from its x to 8 px right of it: any overlap
            // counts, so Shift + click on a single blip selects it
            for (Event* e = beatEvents.get_first(); e; e = next(e)) {
              if (e->type != EV_PERC) continue;
              auto lane = std::find(perc.lanes.begin(), perc.lanes.end(), e->profile);
              if (lane == perc.lanes.end()) continue;
              int k = (int)(lane - perc.lanes.begin());
              float x = worldToScreen(topLeft, {e->time, 0.0f}).x;
              if (k >= k0 && k <= k1 && x <= x1 && x + 8.0f >= x0) e->selected = true;
            }
            box = {};
          } else {
            selectInBox(box.a, box.b);
            box = {};
          }
          click = 0;   // no note / blip placing while boxing
        }

        // A click finishes trimming / moving a clip (and does nothing else)
        if (hovered && click == 1 && clipEdit.mode != CLIP_NONE) {
          commitClipEdit(snappedBeat);
          spans = clipSpans();
          click = 0;
          swallowClick = true;
        }

        // Input: left-click to place/finish. Only on the press: `click` stays 1
        // while the button is held, and any frame drawn meanwhile (playback,
        // mouse movement) would otherwise finish the note and start the next
        // one from its end, over and over.
        if (hovered && click == 1 && clickPressed) {
          // A note picked up with f / l is put back even if another kind of
          // track has been selected since.
          int noteTrack = heldProfile >= 0 ? heldProfile : noteTargetTrack();
          if (inNotes && (placing || dragging || noteTrack >= 0)) {
            if (!placing) {
                // First click: start note (snap already applied above)
                if (focusAtCursor.num != 99999999 && focusAtCursor.den != 99999999)
                  originEv = findNote(beatEvents.get_first(), focusAtCursor);
                if (dragging) {
                  sprintf(anchorExpr, "%f", hoverW.y);
                  Event* e1 = new Event(currently_dragged.x, EV_NOTE_START, hoverR);
                  Event* e2 = new Event(currently_dragged.y, EV_NOTE_END);
                  e1->profile = e2->profile = noteTrack;
                  if (heldProfile >= 0) { e1->gainDb = heldGainDb; e1->word = heldWord; }
                  heldProfile = -1;
                  if ((int)spareIDs.size() > 0) {
                    e1->id = spareIDs[(int)spareIDs.size() - 1];
                    spareIDs.pop_back();
                    e2->id = e1->id;
                  } else {
                    e1->id = nextID;
                    e2->id = nextID++;
                  }
                  beatEvents.insert(e1);
                  beatEvents.insert(e2);
                  e1->time = calc_time(e1->beat);
                  e2->time = calc_time(e2->beat);
                  e1->origin = originEv;
                  beatEvents.inorder();
                  beatEvents.ordered = false;
                  dragging = false;
                  originEv = nullptr;
                  empty = false;
                } else {
                  placing = true;
                  anchorW = hoverW;
                  anchorR = hoverR;
                  sprintf(anchorExpr, "%f", hoverW.y);
                  printf("anchorExpr: %s\n", anchorExpr);
                  anchorBeat = snappedBeat;
                  anchorBeatExact= currentBeat;
                }
            } else {
                // Second click: finish note
                float a = anchorW.x, b = hoverW.x;
                if (a != b) {
                    // A note picked up with l was already saved when it was picked up
                    if (heldProfile < 0) pushUndo();
                    Event* e1;
                    Event* e2;
                    if (anchorBeat > snappedBeat) {
                        e1 = new Event(snappedBeat, EV_NOTE_START, anchorR);
                        e2 = new Event(anchorBeat, EV_NOTE_END);
                    } else {
                        e1 = new Event(anchorBeat, EV_NOTE_START, anchorR);
                        e2 = new Event(snappedBeat, EV_NOTE_END);
                    }
                    e1->profile = e2->profile = noteTrack;
                    if (heldProfile >= 0) { e1->gainDb = heldGainDb; e1->word = heldWord; }
                    if ((int)spareIDs.size() > 0) {
                        e1->id = spareIDs[(int)spareIDs.size() - 1];
                        spareIDs.pop_back();
                        e2->id = e1->id;
                    } else {
                        e1->id = nextID;
                        e2->id = nextID++;
                    }
                    beatEvents.insert(e1);
                    printf("INSERTED\n");
                    beatEvents.insert(e2);
                    e1->time = calc_time(e1->beat);
                    e2->time = calc_time(e2->beat);
                    e1->origin = originEv;
                    //printf("e1->function: %f\n", e1->function.evaluate(b, t, 0, 0));
                    printf("e1 time: %f, e2 time: %f\n", e1->time, e2->time);
                    beatEvents.inorder();
                    beatEvents.ordered = false;
                    originEv = nullptr;
                    empty = false;
                }
                placing = false;
                heldProfile = -1;
            }
          } else if (hoverPercTrack >= 0 && !placing && !dragging && !closestBlip) {
            // The blip's height is its track's lane; the stored value is only
            // used by MIDI export (as an octave, 4 = C4).
            {
              pushUndo();
              Event* ev = new Event(snappedBeat, "4", EV_PERC);
              ev->profile = hoverPercTrack;
              // Unique id, so the blip can be removed without touching other
              // id-0 events (beats, foci) at the same beat
              if ((int)spareIDs.size() > 0) {
                ev->id = spareIDs.back();
                spareIDs.pop_back();
              } else {
                ev->id = nextID++;
              }
              ev->time = calc_time(ev->beat);
              beatEvents.insert(ev);
              beatEvents.inorder();
            }
          }
        }

        drawSubPanels(renderer, perc, audio, nw.x1, nw.x2, topLeft);
        drawClips(renderer, audio, nw.x1, nw.x2, topLeft, spans, hoverClip, snappedBeat);

        // Blips being moved: where they'd land
        if (moveSel.active) {
          for (Event* s : moveSel.starts) {
            if (s->type != EV_PERC) continue;
            auto lane = std::find(perc.lanes.begin(), perc.lanes.end(), s->profile);
            if (lane == perc.lanes.end()) continue;
            float cy = perc.laneTop((int)(lane - perc.lanes.begin())) - PERC_LANE_H / 2;
            float x = worldToScreen(topLeft, {calc_time(s->beat + moveDelta), 0.0f}).x;
            if (cy - 6 > perc.bottom && cy + 6 < perc.top && x >= nw.x1 && x + 8 <= nw.x2)
              renderer.addPercBlip(x, cy, 12.0f, 9.0f, 0.9f, 0.9f, 0.9f);
          }
        }

        // Hover marker in the perc strip: where a click puts a blip
        if (hoverPercTrack >= 0 && !placing && !dragging) {
          int k = perc.laneAt(hover.y);
          float cy = perc.laneTop(k) - PERC_LANE_H / 2;
          float cx = worldToScreen(topLeft, {snappedTime, 0.0f}).x;
          if (cy > perc.bottom && cy < perc.top && cx >= nw.x1 && cx <= nw.x2)
            renderer.addCircle(cx, cy, 4.0f, 0.8f, 0.2f, 0.2f);
        }

        if (snap_harmonics && harmMode == HARM_SCALE) {
          char buf[160];
          std::snprintf(buf, sizeof buf, "Scale: %s on %u/%u    -: %s  |  right-click a note: make it the 1  |  h: next mode",
                        scaleMinor ? "minor" : "major", scaleRoot.num, scaleRoot.den, scaleMinor ? "major" : "minor");
          laneLabels.push_back(buf);
          renderer.addText(laneLabels.back().c_str(), topLeft.x + 3, topLeft.y - 16, 13.0f, glm::vec4(0.55f, 0.8f, 1.0f, 1.0f));
        } else if (inverseHarmony) {
          renderer.addText("Inverse harmony (-)", topLeft.x + 3, topLeft.y - 16, 13.0f, glm::vec4(1.0f, 0.63f, 0.353f, 1.0f));
        }

        if (gainEdit.active) drawGainBox(renderer, topLeft, bottomRight);
        if (wordEdit.active) drawWordBox(renderer, topLeft, bottomRight);
    }

    // The word box, under its note (kept inside the notes area)
    void drawWordBox(VulkanRenderer& renderer, Vec2 topLeft, Vec2 bottomRight) {
        Event* note = wordEdit.target;
        if (!note || !hasEvent(note)) { wordEdit = {}; return; }
        const float h = 40.0f;
        laneLabels.push_back(wordEdit.text + "_");
        const std::string& typed = laneLabels.back();
        const float w = std::max(450.0f, 8.0f * (float)typed.size() + 20.0f);
        Vec2 p = worldToScreen(topLeft, {note->time, ratio_to_octave(note->ratio)});
        float x = std::clamp(p.x, topLeft.x + 4, std::max(topLeft.x + 4, bottomRight.x - w - 4));
        float y = std::clamp(p.y - h - 8, bottomRight.y + 4, std::max(bottomRight.y + 4, topLeft.y - h - 4));
        renderer.addRect(x - 1, y - 1, w + 2, h + 2, 0.95f, 0.85f, 0.3f);   // border
        renderer.addRect(x, y, w, h, 0.10f, 0.10f, 0.12f);
        renderer.addText(typed.c_str(), x + 6, y + 5, 14.0f, glm::vec4(1.0f, 1.0f, 1.0f, 1.0f));
        laneLabels.push_back(std::string("Word for this note:   Enter  |  Tab / Shift+Tab: next / previous note  |  Esc") +
                             (showWords ? "" : "   (Show words is off)"));
        renderer.addText(laneLabels.back().c_str(), x + 6, y + h - 15, 12.0f, glm::vec4(0.8f, 0.8f, 0.8f, 1.0f));
    }

    // The note gain box, next to the first of its notes (kept inside the notes area)
    void drawGainBox(VulkanRenderer& renderer, Vec2 topLeft, Vec2 bottomRight) {
        const float w = 210.0f, h = 40.0f;
        if (gainEdit.lane >= 0) {   // a global lane's value, under the lane's title
            const bool tempo = gainEdit.lane == GLOBAL_TEMPO;
            float x = std::clamp(xOfBeat(topLeft, gainEdit.beat), topLeft.x + 4, std::max(topLeft.x + 4, bottomRight.x - w - 4));
            float y = topLeft.y - h - 40;
            renderer.addRect(x - 1, y - 1, w + 2, h + 2, 0.95f, 0.85f, 0.3f);
            renderer.addRect(x, y, w, h, 0.10f, 0.10f, 0.12f);
            char title[48];
            std::snprintf(title, sizeof title, "%s at beat %.2f:", tempo ? "Tempo" : "Master gain", gainEdit.beat);
            laneLabels.push_back(title);
            renderer.addText(laneLabels.back().c_str(), x + 6, y + h - 15, 12.0f, glm::vec4(0.8f, 0.8f, 0.8f, 1.0f));
            laneLabels.push_back(gainEdit.text + (tempo ? "_ BPM    Enter / Esc" : "_ dB    Enter / Esc"));
            renderer.addText(laneLabels.back().c_str(), x + 6, y + 5, 14.0f, glm::vec4(1.0f, 1.0f, 1.0f, 1.0f));
            return;
        }
        Event* first = nullptr;
        for (Event* e : gainEdit.targets)
          if (!first || e->beat < first->beat) first = e;
        Vec2 p = {topLeft.x + 20, topLeft.y - 60};
        if (first && hasEvent(first))
          p = worldToScreen(topLeft, {first->time, ratio_to_octave(first->ratio)});
        float x = std::clamp(p.x, topLeft.x + 4, std::max(topLeft.x + 4, bottomRight.x - w - 4));
        float y = std::clamp(p.y + 10, bottomRight.y + 4, std::max(bottomRight.y + 4, topLeft.y - h - 4));

        renderer.addRect(x - 1, y - 1, w + 2, h + 2, 0.95f, 0.85f, 0.3f);   // border
        renderer.addRect(x, y, w, h, 0.10f, 0.10f, 0.12f);

        // Current gain: shared by all the notes, or "mixed"
        bool same = true;
        for (Event* e : gainEdit.targets)
          if (std::abs(e->gainDb - gainEdit.targets[0]->gainDb) > 1e-4f) same = false;
        char now[32];
        if (same) std::snprintf(now, sizeof now, "%+.1f dB", gainEdit.targets[0]->gainDb);
        else      std::snprintf(now, sizeof now, "mixed");
        size_t n = gainEdit.targets.size();
        laneLabels.push_back("Gain of " + std::to_string(n) + (n == 1 ? " note" : " notes") +
                             " (now " + now + "):");
        renderer.addText(laneLabels.back().c_str(), x + 6, y + h - 15, 12.0f, glm::vec4(0.8f, 0.8f, 0.8f, 1.0f));
        laneLabels.push_back(gainEdit.text + "_ dB    Enter / Esc");
        renderer.addText(laneLabels.back().c_str(), x + 6, y + 5, 14.0f, glm::vec4(1.0f, 1.0f, 1.0f, 1.0f));
    }

    // Clips in the audio strip: a box in the track's colour with a low-res
    // waveform (the peak per screen column), plus the take being recorded
    // and the preview of a clip being trimmed or moved.
    void drawClips(VulkanRenderer& renderer, const SubPanel& audio, float x1, float x2, Vec2 topLeft,
                   const std::vector<ClipSpan>& spans, const ClipSpan& hoverClip, float snappedBeat) {
        const double sampleRate = engine ? engine->sampleRate : 0.0;
        auto laneOf = [&](int track) {
          auto it = std::find(audio.lanes.begin(), audio.lanes.end(), track);
          return it == audio.lanes.end() ? -1 : (int)(it - audio.lanes.begin());
        };
        auto outline = [&](float xa, float xb, float yb, float yt, ui::Color c) {
          panelRect(renderer, audio, x1, x2, xa, yb, xb - xa, 1, c);
          panelRect(renderer, audio, x1, x2, xa, yt - 1, xb - xa, 1, c);
          panelRect(renderer, audio, x1, x2, xa, yb, 1, yt - yb, c);
          panelRect(renderer, audio, x1, x2, xb - 1, yb, 1, yt - yb, c);
        };

        for (const ClipSpan& sp : spans) {
          int k = laneOf(sp.start->profile);
          if (k < 0) continue;
          float yt = audio.laneTop(k) - 3, yb = audio.laneTop(k) - AUDIO_LANE_H + 3;
          float xs = worldToScreen(topLeft, {sp.start->time, 0.0f}).x;
          float xe = worldToScreen(topLeft, {sp.end->time, 0.0f}).x;
          if (xe < x1 || xs > x2) continue;
          ui::Color c = trackColor(sp.start->profile);
          panelRect(renderer, audio, x1, x2, xs, yb, xe - xs, yt - yb, {c.r * 0.35f, c.g * 0.35f, c.b * 0.35f});

          // Waveform: for each 2px column, the loudest peak block it covers
          const Clip* clip = clipOf(sp.start);
          if (clip && !clip->peaks.empty() && sampleRate > 0) {
            float mid = (yt + yb) / 2, half = (yt - yb) / 2 - 1;
            ui::Color wc = {c.r * 0.9f, c.g * 0.9f, c.b * 0.9f};
            auto sampleAt = [&](float px) {
              return (double)clip->startSample + (screenToWorld(topLeft, {px, 0.0f}).x - sp.start->time) * sampleRate;
            };
            for (float px = std::max(xs, x1); px < std::min(xe, x2); px += 2) {
              double a = sampleAt(px), b = sampleAt(px + 2);
              long p0 = std::max(0L, (long)(a / Clip::PEAK_BLOCK));
              long p1 = std::min((long)clip->peaks.size() - 1, (long)(b / Clip::PEAK_BLOCK));
              float peak = 0.0f;
              for (long i = p0; i <= p1; i++) peak = std::max(peak, clip->peaks[i]);
              float h = std::min(peak, 1.0f) * half;
              if (h >= 0.5f) panelRect(renderer, audio, x1, x2, px, mid - h, 1, 2 * h, wc);
            }
          }

          bool hovered = sp.start == hoverClip.start;
          outline(xs, xe, yb, yt, hovered ? ui::Color{0.9f, 0.9f, 0.9f} : ui::Color{c.r * 0.7f, c.g * 0.7f, c.b * 0.7f});

          // File name, when the lane is fully visible and the box is wide enough
          if (clip && xe - xs > 60 && yb - 3 >= audio.bottom - 0.5f && yt + 3 <= audio.top + 0.5f && xs >= x1) {
            laneLabels.push_back(std::filesystem::path(clip->file).stem().string());
            renderer.addText(laneLabels.back().c_str(), xs + 4, yt - 13, 12.0f, glm::vec4(0.9f, 0.9f, 0.9f, 1.0f));
          }
        }

        // Clip being trimmed or moved: its new extent, in yellow
        if (clipEdit.mode != CLIP_NONE) {
          int k = laneOf(clipEdit.span.start->profile);
          if (k >= 0) {
            auto [sb, eb] = clipEditExtent(snappedBeat);
            float xs = worldToScreen(topLeft, {calc_time(sb), 0.0f}).x;
            float xe = worldToScreen(topLeft, {calc_time(eb), 0.0f}).x;
            outline(xs, xe, audio.laneTop(k) - AUDIO_LANE_H + 2, audio.laneTop(k) - 2, {0.95f, 0.85f, 0.3f});
          }
        }

        // Take being recorded: armed lanes are tinted red from where playback started
        if (recording) {
          float xs = std::max(x1, worldToScreen(topLeft, {recordStartTime, 0.0f}).x);
          for (int k = 0; k < (int)audio.lanes.size(); k++) {
            if (!g_tracks[audio.lanes[k]].armed || xs >= x2) continue;
            float yt = audio.laneTop(k) - 3, yb = audio.laneTop(k) - AUDIO_LANE_H + 3;
            panelRect(renderer, audio, x1, x2, xs, yb, x2 - xs, yt - yb, {0.35f, 0.08f, 0.08f});
            if (yb - 3 >= audio.bottom - 0.5f && yt + 3 <= audio.top + 0.5f)
              renderer.addText("Recording", xs + 4, yt - 13, 12.0f, glm::vec4(1.0f, 0.6f, 0.6f, 1.0f));
          }
        }
    }

    // Draws the perc and audio strips: lanes, the rhythm splits (EV_BEAT
    // events and whole beats) so placement lines up with the notes, the
    // playhead, and the perc blips.
    void drawSubPanels(VulkanRenderer& renderer, const SubPanel& perc, const SubPanel& audio,
                       float x1, float x2, Vec2 topLeft) {
        // Divider bars between notes / perc / audio
        renderer.addRect(x1, perc.top, x2 - x1, SUB_DIVIDER, 0.35f, 0.35f, 0.38f);
        renderer.addRect(x1, audio.top, x2 - x1, SUB_DIVIDER, 0.35f, 0.35f, 0.38f);

        // Beat lines in the visible time range: (x, is a whole beat)
        std::vector<std::pair<float, bool>> beatXs;
        float t0 = std::max(0.0f, screenToWorld(topLeft, {x1, 0.0f}).x);
        float t1 = screenToWorld(topLeft, {x2, 0.0f}).x;
        if (t1 > t0) {
          int b0 = (int)std::floor(calc_beat(t0));
          int b1 = (int)std::ceil(calc_beat(t1));
          for (int i = std::max(b0, 0); i <= b1 && i - b0 < 2000; i++)
            beatXs.push_back({worldToScreen(topLeft, {calc_time((float)i), 0.0f}).x, true});
        }
        Event* e = beatEvents.get_first();
        if (e && e->type != EV_BEAT) e = next_type(e, EV_BEAT);
        for (; e; e = next_type(e, EV_BEAT)) {
          float x = worldToScreen(topLeft, {e->time, 0.0f}).x;
          if (x >= x1 && x <= x2) beatXs.push_back({x, false});
        }

        float playheadX = worldToScreen(topLeft, {playhead_time, 0.0f}).x;
        float loopX     = worldToScreen(topLeft, {loop_end, 0.0f}).x;
        drawPercPanel(renderer, perc, x1, x2, topLeft, beatXs, playheadX, loopX);
        drawSubPanel(renderer, audio, x1, x2, beatXs, playheadX, loopX, "No audio tracks");
    }

    // The perc strip: a small canvas like the notes area (a little lighter),
    // with a thin line per perc track carrying its blips and the same rhythm
    // lines (with notches) the notes area draws.
    void drawPercPanel(VulkanRenderer& renderer, const SubPanel& perc, float x1, float x2, Vec2 topLeft,
                       const std::vector<std::pair<float, bool>>& beatXs, float playheadX, float loopX) {
        panelRect(renderer, perc, x1, x2, x1, perc.bottom, x2 - x1, perc.height(), {0.06f, 0.06f, 0.07f});

        // Clip bounds for the canvas helpers (y-up: "top left" has the larger y)
        Vec2 ptl = {x1, perc.top}, pbr = {x2, perc.bottom};
        const ui::Color rhythm = {0.47f, 0.47f, 0.63f};

        for (int k = 0; k < (int)perc.lanes.size(); k++) {
          float cy = perc.laneTop(k) - PERC_LANE_H / 2;
          if (cy - PERC_LANE_H / 2 >= perc.top || cy + PERC_LANE_H / 2 <= perc.bottom) continue;

          ui::Color c = trackColor(perc.lanes[k]);
          panelRect(renderer, perc, x1, x2, x1, cy, x2 - x1, 1, {c.r * 0.45f, c.g * 0.45f, c.b * 0.45f});

          // Whole beats: plain rhythm lines
          for (auto [x, whole] : beatXs)
            if (whole) addCanvasRect(renderer, ptl, pbr, x, cy - 15, 1, 30, rhythm.r, rhythm.g, rhythm.b);
          // Splits: rhythm lines with their notches
          Event* e = beatEvents.get_first();
          if (e && e->type != EV_BEAT) e = next_type(e, EV_BEAT);
          for (; e; e = next_type(e, EV_BEAT)) {
            float x = worldToScreen(topLeft, {e->time, 0.0f}).x;
            if (x >= x1 && x <= x2)
              drawRhythmLine(e, {x, cy}, {e->beatL, e->beatR}, renderer, ptl, pbr);
          }
        }

        panelRect(renderer, perc, x1, x2, loopX, perc.bottom, 1, perc.height(), {0.235f, 0.235f, 0.235f});
        panelRect(renderer, perc, x1, x2, playheadX, perc.bottom, 1, perc.height(), {0.784f, 0.08f, 0.08f});
        if (split_start >= 0.0f) {
          float sx0 = worldToScreen(topLeft, {calc_time(split_start), 0.0f}).x;
          panelRect(renderer, perc, x1, x2, sx0, perc.bottom, 1, perc.height(), {0.8f, 0.7f, 0.3f});
        }
        if (perc.lanes.empty() && perc.height() >= 16)
          renderer.addText("No perc tracks", x1 + 8, perc.top - 16, 13.0f, glm::vec4(0.5f, 0.5f, 0.5f, 1.0f));

        // Blips, on their track's line
        const float blipH = 10.0f, blipW = 8.0f;
        Event* e = beatEvents.get_first();
        if (e && e->type != EV_PERC) e = next_type(e, EV_PERC);
        for (; e; e = next_type(e, EV_PERC)) {
          auto lane = std::find(perc.lanes.begin(), perc.lanes.end(), e->profile);
          if (lane == perc.lanes.end()) continue;
          float cy = perc.laneTop((int)(lane - perc.lanes.begin())) - PERC_LANE_H / 2;
          float x = worldToScreen(topLeft, {e->time, 0.0f}).x;
          if (cy - blipH / 2 < perc.bottom || cy + blipH / 2 > perc.top) continue;
          if (x < x1 || x + blipW > x2) continue;
          ui::Color c = trackColor(e->profile);
          if (e->selected)   // yellow outline behind the blip, as for notes
            renderer.addRect(x - 2, cy - blipH / 2 - 2, blipW + 4, blipH + 4, 1.0f, 1.0f, 0.26f);
          renderer.addPercBlip(x, cy, blipH, blipW, c.r, c.g, c.b);
        }
    }
};


// --- Load binary song file ---
bool load_song(const std::string& path,
               Canvas2D* canvas,
               std::vector<Track>& tracks, uint32_t* nextID,
               std::vector<std::vector<Clip>>& clipsOut, float sampleRate,
               std::vector<std::vector<AutoLane>>& autoOut,
               std::array<std::vector<AutoPoint>, GLOBAL_LANES>& globalOut, float& baseBpm,
               anim::Scene& sceneOut)
{
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return false;

    char magic[4];
    f.read(magic, 4);
    if (std::strncmp(magic, "SONN", 4) != 0) {
        throw std::runtime_error("Invalid file format");
    }

    canvas->beatEvents.remove_all();

    uint32_t eventCount;
    float v;
    std::string expr;
    int t, l, p;
    uint32_t id, numR, denR, numB, denB;
    uint32_t next_id = 0;
    std::vector<Event*> beatEvs;   // in file order, for the NGDB section
    struct ClipEntry { std::string file; uint64_t startSample = 0; };
    std::vector<std::vector<ClipEntry>> clipEntries;   // CLIP section, as saved
    // Time events are from before the tempo lane, when they only set the
    // drawing scale, not what played: skip them.

    f.read(reinterpret_cast<char*>(&eventCount), sizeof(eventCount));

    for (int i = 0; i < (int)eventCount; i++) {
      f.read(reinterpret_cast<char*>(&v), sizeof(float));
      f.read(reinterpret_cast<char*>(&l), sizeof(int));
      f.seekg(l, std::ios::cur);
      f.read(reinterpret_cast<char*>(&t), sizeof(t));
    }

    // Read beat events

    f.read(reinterpret_cast<char*>(&eventCount), sizeof(eventCount));
    if (eventCount > 0)
      empty = false;

    for (int i = 0; i < (int)eventCount; i++) {
      f.read(reinterpret_cast<char*>(&v), sizeof(float));
      f.read(reinterpret_cast<char*>(&l), sizeof(int));
      if (!f || l < 0 || l > 4096) return false;   // damaged file
      expr.resize(l);
      f.read(expr.data(), l);
      f.read(reinterpret_cast<char*>(&t), sizeof(t));
      f.read(reinterpret_cast<char*>(&id), sizeof(uint32_t));
      f.read(reinterpret_cast<char*>(&numR), sizeof(uint32_t));
      f.read(reinterpret_cast<char*>(&denR), sizeof(uint32_t));
      f.read(reinterpret_cast<char*>(&numB), sizeof(uint32_t));
      f.read(reinterpret_cast<char*>(&denB), sizeof(uint32_t));
      f.read(reinterpret_cast<char*>(&p), sizeof(int));
      Event* toInsert;
      if (l != 0)
        toInsert = canvas->createEvExpr(v, expr, t);
      else
        toInsert = canvas->createEv(v, t);
      toInsert->id = id;
      if (toInsert->id > next_id) {
        next_id = toInsert->id;
      }
      toInsert->num = numB;
      toInsert->den = denB;
      if (toInsert->den != 0)
        toInsert->primeFactors = getPrimeFactors(denB);
      toInsert->ratio = {numR, denR};
      toInsert->time = calc_time(v);
      toInsert->profile = p;
      canvas->beatEvents.insert(toInsert);
      beatEvs.push_back(toInsert);
    }
    *nextID = next_id + 1;
    canvas->beatEvents.reparent_tree();

    uint32_t profileCount;
    f.read(reinterpret_cast<char*>(&profileCount), sizeof(profileCount));

    if (!f || profileCount == 0 || profileCount > (uint32_t)MAX_TRACKS) {
        return false;
    }

    std::vector<Track> loaded;
    for (uint32_t i = 0; i < profileCount; i++)
        loaded.push_back(makeTrack(TrackType::Standard, i, i));

    for (Track& tr : loaded) {
        for (int j = 0; j < 3; j++) {
            OSCSettings* osc = &(tr.profile.settings[j]);

            int32_t wave;
            f.read(reinterpret_cast<char*>(&wave), sizeof(wave));
            osc->waveType = static_cast<WaveformType>(wave);

            f.read(reinterpret_cast<char*>(&osc->attack),  sizeof(float));
            f.read(reinterpret_cast<char*>(&osc->decay),   sizeof(float));
            f.read(reinterpret_cast<char*>(&osc->sustain), sizeof(float));
            f.read(reinterpret_cast<char*>(&osc->release), sizeof(float));
            f.read(reinterpret_cast<char*>(&osc->gain),    sizeof(float));
        }
    }

    // Optional tagged sections. Files saved before Pd support have none, and
    // files saved before tracks have no TRKS.
    bool hasTracks = false;
    char tag[4];
    while (f.read(tag, 4)) {
        if (std::strncmp(tag, "PDPT", 4) == 0) {
            for (Track& tr : loaded) {
                uint32_t len = 0;
                if (!f.read(reinterpret_cast<char*>(&len), sizeof(len))) break;
                tr.pdPatch.assign(len, '\0');
                f.read(tr.pdPatch.data(), len);
            }
        } else if (std::strncmp(tag, "PDGN", 4) == 0) {
            for (Track& tr : loaded)
                f.read(reinterpret_cast<char*>(&tr.gainDb), sizeof(float));
        } else if (std::strncmp(tag, "TRKS", 4) == 0) {
            for (Track& tr : loaded) {
                int32_t type = 0;
                uint32_t len = 0;
                f.read(reinterpret_cast<char*>(&type), sizeof(type));
                f.read(reinterpret_cast<char*>(&len), sizeof(len));
                if (!f || len > 1024) return false;
                tr.type = static_cast<TrackType>(std::clamp(type, 0, 2));
                tr.name.assign(len, '\0');
                f.read(tr.name.data(), len);
                f.read(reinterpret_cast<char*>(&tr.color.r), sizeof(float));
                f.read(reinterpret_cast<char*>(&tr.color.g), sizeof(float));
                f.read(reinterpret_cast<char*>(&tr.color.b), sizeof(float));
                uint8_t flags[3] = {};
                f.read(reinterpret_cast<char*>(flags), sizeof flags);
                tr.mute = flags[0]; tr.solo = flags[1]; tr.armed = flags[2];
                for (int j = 0; j < 3; j++) {
                    f.read(reinterpret_cast<char*>(&tr.profile.settings[j].freq), sizeof(float));
                    f.read(reinterpret_cast<char*>(&tr.profile.settings[j].hold), sizeof(float));
                }
            }
            hasTracks = true;
        } else if (std::strncmp(tag, "CLIP", 4) == 0) {
            // Just the list here: the audio is read at the end, for the
            // clips that are on the timeline
            clipEntries.assign(loaded.size(), {});
            for (size_t i = 0; i < loaded.size(); i++) {
                uint32_t count = 0;
                if (!f.read(reinterpret_cast<char*>(&count), sizeof(count)) || count > 100000) return false;
                clipEntries[i].resize(count);
                for (ClipEntry& c : clipEntries[i]) {
                    uint32_t len = 0;
                    f.read(reinterpret_cast<char*>(&len), sizeof(len));
                    if (!f || len > 4096) return false;
                    c.file.assign(len, '\0');
                    f.read(c.file.data(), len);
                    f.read(reinterpret_cast<char*>(&c.startSample), sizeof(c.startSample));
                }
            }
        } else if (std::strncmp(tag, "VST3", 4) == 0) {
            auto getBytes = [&f](auto& out) {
                uint32_t len = 0;
                if (!f.read(reinterpret_cast<char*>(&len), sizeof(len)) || len > (64u << 20)) return false;
                out.resize(len);
                return (bool)f.read(reinterpret_cast<char*>(out.data()), len);
            };
            for (Track& tr : loaded) {
                int32_t tuning = 0;
                uint32_t nfx = 0;
                if (!getBytes(tr.vstInstrument) || !getBytes(tr.vstEffects)) return false;
                f.read(reinterpret_cast<char*>(&tuning), sizeof(tuning));
                tr.tuning = std::clamp<int32_t>(tuning, 0, vst3::TUNING_MODES - 1);
                if (!getBytes(tr.instrumentState)) return false;
                if (!f.read(reinterpret_cast<char*>(&nfx), sizeof(nfx)) || nfx > 256) return false;
                tr.effectStates.resize(nfx);
                for (auto& st : tr.effectStates)
                    if (!getBytes(st)) return false;
            }
        } else if (std::strncmp(tag, "REFF", 4) == 0) {
            float r = 0.0f;
            f.read(reinterpret_cast<char*>(&r), sizeof(r));
            if (f && r > 0.0f && std::isfinite(r)) {
                ref = r;
                char buf[32];
                std::snprintf(buf, sizeof buf, "%g", r);
                g_settings.refFreq = buf;
            }
        } else if (std::strncmp(tag, "NGDB", 4) == 0) {
            uint32_t count = 0;
            f.read(reinterpret_cast<char*>(&count), sizeof(count));
            for (uint32_t k = 0; f && k < count; k++) {
                float db = 0.0f;
                f.read(reinterpret_cast<char*>(&db), sizeof(db));
                if (f && k < beatEvs.size() && std::isfinite(db)) beatEvs[k]->gainDb = db;
            }
        } else if (std::strncmp(tag, "AUTO", 4) == 0) {
            auto getString = [&f](std::string& out) {
                uint32_t len = 0;
                if (!f.read(reinterpret_cast<char*>(&len), sizeof(len)) || len > 4096) return false;
                out.assign(len, '\0');
                return (bool)f.read(out.data(), len);
            };
            autoOut.assign(MAX_TRACKS, {});
            for (size_t i = 0; i < loaded.size(); i++) {
                Track& tr = loaded[i];
                int32_t sel = AUTO_VELOCITY;
                uint32_t lanes = 0;
                f.read(reinterpret_cast<char*>(&sel), sizeof(sel));
                f.read(reinterpret_cast<char*>(&tr.autoParam), sizeof(tr.autoParam));
                if (!getString(tr.autoName)) return false;
                tr.autoPlugin = sel == AUTO_TRACK_GAIN ? sel : std::max<int32_t>(sel, AUTO_NONE);
                if (!f.read(reinterpret_cast<char*>(&lanes), sizeof(lanes)) || lanes > 100000) return false;
                for (uint32_t k = 0; k < lanes; k++) {
                    AutoLane lane;
                    int32_t plugin = 0;
                    uint32_t n = 0;
                    f.read(reinterpret_cast<char*>(&plugin), sizeof(plugin));
                    f.read(reinterpret_cast<char*>(&lane.param), sizeof(lane.param));
                    if (!getString(lane.name)) return false;
                    if (!f.read(reinterpret_cast<char*>(&n), sizeof(n)) || n > (16u << 20)) return false;
                    lane.plugin = plugin == AUTO_TRACK_GAIN ? plugin : std::max(0, plugin);
                    lane.points.resize(n);
                    for (AutoPoint& pt : lane.points) {
                        f.read(reinterpret_cast<char*>(&pt.beat), sizeof(float));
                        f.read(reinterpret_cast<char*>(&pt.value), sizeof(float));
                    }
                    if (!f) return false;
                    std::sort(lane.points.begin(), lane.points.end(),
                              [](const AutoPoint& a, const AutoPoint& b) { return a.beat < b.beat; });
                    autoOut[i].push_back(std::move(lane));
                }
            }
        } else if (std::strncmp(tag, "GLOB", 4) == 0) {
            uint32_t lanes = 0;
            f.read(reinterpret_cast<char*>(&baseBpm), sizeof(float));
            if (!f.read(reinterpret_cast<char*>(&lanes), sizeof(lanes))) return false;
            for (uint32_t k = 0; k < lanes; k++) {
                uint32_t n = 0;
                if (!f.read(reinterpret_cast<char*>(&n), sizeof(n)) || n > (16u << 20)) return false;
                std::vector<AutoPoint> pts(n);
                for (AutoPoint& pt : pts) {
                    f.read(reinterpret_cast<char*>(&pt.beat), sizeof(float));
                    f.read(reinterpret_cast<char*>(&pt.value), sizeof(float));
                }
                if (!f) return false;
                if (k < GLOBAL_LANES) globalOut[k] = std::move(pts);
            }
        } else if (std::strncmp(tag, "WORD", 4) == 0) {
            uint32_t count = 0;
            f.read(reinterpret_cast<char*>(&count), sizeof(count));
            for (uint32_t k = 0; f && k < count; k++) {
                uint32_t len = 0;
                if (!f.read(reinterpret_cast<char*>(&len), sizeof(len)) || len > 4096) break;
                std::string w(len, '\0');
                if (!f.read(w.data(), len)) break;
                if (k < beatEvs.size()) beatEvs[k]->word = std::move(w);
            }
        } else if (std::strncmp(tag, "VIEW", 4) == 0) {
            uint32_t len = 0;
            if (!f.read(reinterpret_cast<char*>(&len), sizeof(len)) || len > 4096) break;
            std::string v(len, '\0');
            if (!f.read(v.data(), len)) break;
            // Fields in order; a shorter (older) section leaves the rest as they are
            ViewState view = canvas->viewState();
            size_t pos = 0;
            auto get = [&](auto& x) {
                if (pos + sizeof x > v.size()) return false;
                std::memcpy(&x, v.data() + pos, sizeof x);
                pos += sizeof x;
                return true;
            };
            uint8_t flags = (view.scaleMinor ? 1 : 0) | (view.inverseHarmony ? 2 : 0);
            get(view.x0) && get(view.y0) && get(view.sx) && get(view.sy) && get(view.harmMode) &&
                get(view.scaleRoot.num) && get(view.scaleRoot.den) && get(flags);
            view.scaleMinor = flags & 1;
            view.inverseHarmony = flags & 2;
            canvas->applyViewState(view);
        } else if (std::strncmp(tag, "ANIM", 4) == 0) {
            uint32_t len = 0;
            if (!f.read(reinterpret_cast<char*>(&len), sizeof(len)) || len > (64u << 20)) break;
            std::string a(len, '\0');
            if (!f.read(a.data(), len)) break;
            std::string err;
            if (!anim::deserialize(a, sceneOut, &err))
                fprintf(stderr, "%s: %s\n", path.c_str(), err.c_str());
        } else {
            break;
        }
    }

    if (!hasTracks && (int)loaded.size() < MAX_TRACKS) {
        // Pre-track file: the profiles become standard tracks, and the perc
        // blips (which had no profile of their own) move to a new perc track.
        int percIndex = (int)loaded.size();
        loaded.push_back(makeTrack(TrackType::Perc, percIndex, 0));
        loaded.back().pdPatch = percPatchName(1);
        for (Event* e = canvas->beatEvents.get_first(); e; e = next(e))
            if (e->type == EV_PERC) e->profile = percIndex;
    }

    // Events pointing at a track that doesn't exist go to the first one, and
    // perc blips and rhythm splits from older files get ids of their own
    for (Event* e = canvas->beatEvents.get_first(); e; e = next(e)) {
        if (e->profile < 0 || e->profile >= (int)loaded.size()) e->profile = 0;
        if ((e->type == EV_PERC || e->type == EV_BEAT) && e->id == 0) e->id = (*nextID)++;
    }

    // Clips. The list keeps every take ever laid down (undo refers to them
    // by index), but once loaded there's no history: only clips the timeline
    // uses are kept, renumbered, and only their audio is read. (kiss.son had
    // 887 clips, 800 MB of audio, of which 21 were on the timeline.)
    clipsOut.assign(MAX_TRACKS, {});
    {
        std::vector<std::vector<int32_t>> newId(clipEntries.size());
        for (size_t t = 0; t < clipEntries.size(); t++) newId[t].assign(clipEntries[t].size(), -1);
        for (Event* e = canvas->beatEvents.get_first(); e; e = next(e)) {
            if (e->type != EV_AUDIO_START && e->type != EV_AUDIO_END) continue;
            const int t = e->profile;
            if (t < 0 || t >= (int)clipEntries.size() || e->id >= clipEntries[t].size()) continue;   // dangling stays dangling
            int32_t& n = newId[t][e->id];
            if (n < 0) {
                n = (int32_t)clipsOut[t].size();
                Clip c;
                c.file = clipEntries[t][e->id].file;
                c.startSample = clipEntries[t][e->id].startSample;
                clipsOut[t].push_back(std::move(c));
            }
            e->id = (uint32_t)n;
        }
    }
    {
        // Each file once (split clips share one), several at a time
        std::vector<std::string> files;
        std::map<std::string, size_t> fileIndex;
        for (auto& list : clipsOut)
            for (Clip& c : list)
                if (fileIndex.emplace(c.file, files.size()).second) files.push_back(c.file);
        std::vector<Clip> audio(files.size());   // samples + peaks per file
        std::atomic<size_t> nextFile{0};
        auto work = [&] {
            for (size_t k; (k = nextFile.fetch_add(1)) < files.size();) {
                audio[k].samples = loadClipAudio(files[k], sampleRate);   // missing file: silent clip
                audio[k].computePeaks();
            }
        };
        const size_t threads = std::min<size_t>(files.size(), std::clamp(std::thread::hardware_concurrency(), 1u, 8u));
        std::vector<std::thread> pool;
        for (size_t k = 1; k < threads; k++) pool.emplace_back(work);
        work();
        for (std::thread& th : pool) th.join();
        std::vector<const Clip*> owner(files.size(), nullptr);   // the clip that took the file's audio
        for (auto& list : clipsOut)
            for (Clip& c : list) {
                const size_t k = fileIndex[c.file];
                if (!owner[k]) {
                    c.samples = std::move(audio[k].samples);
                    c.peaks = std::move(audio[k].peaks);
                    owner[k] = &c;
                } else {   // another clip of the same file
                    c.samples = owner[k]->samples;
                    c.peaks = owner[k]->peaks;
                }
            }
    }

    tracks = std::move(loaded);
    clipsOut.resize(MAX_TRACKS);
    autoOut.resize(MAX_TRACKS);
    f.close();
    return true;
}

// Draws a frame `m` pixels wide around the note window (nw is y-up: y1 = bottom, y2 = top)
void drawMargin(VulkanRenderer& renderer, CurrentBox& nw, float m = 5.0f) {
    const float c = 0.07f;
    const float w = nw.x2 - nw.x1, h = nw.y2 - nw.y1;
    renderer.addRect(nw.x1 - m, nw.y2,     w + 2 * m, m, c, c, c);  // top
    renderer.addRect(nw.x1 - m, nw.y1 - m, w + 2 * m, m, c, c, c);  // bottom
    renderer.addRect(nw.x1 - m, nw.y1,     m, h,         c, c, c);  // left
    renderer.addRect(nw.x2,     nw.y1,     m, h,         c, c, c);  // right
}

static Canvas2D gBeatOctCanvas;

static const char* waveName(WaveformType w) {
    switch (w) {
        case WaveformType::Sine:     return "Sine";
        case WaveformType::Square:   return "Square";
        case WaveformType::Saw:      return "Saw";
        case WaveformType::Triangle: return "Triangle";
        default:                     return "Noise";
    }
}

static WaveformType nextWave(WaveformType w) {
    switch (w) {
        case WaveformType::Sine:     return WaveformType::Square;
        case WaveformType::Square:   return WaveformType::Saw;
        case WaveformType::Saw:      return WaveformType::Triangle;
        case WaveformType::Triangle: return WaveformType::Noise;
        default:                     return WaveformType::Sine;
    }
}

// Track panel geometry, in pixels
constexpr float TRACK_PANEL_W  = 230.0f;
constexpr float ANIM_PANEL_W   = 310.0f;   // the animation inspector, right of the stage
constexpr float TRACK_ROW_H    = 46.0f;
constexpr float TRACK_HEADER_H = 22.0f;
constexpr float TRACK_FOOTER_H = 26.0f;

// Signal chain bar geometry, in pixels
constexpr float CHAIN_BAR_H    = 190.0f;
constexpr float CHAIN_TITLE_H  = 20.0f;
constexpr float CHAIN_CARD_W   = 236.0f;
constexpr float CHAIN_CARD_GAP = 16.0f;   // room for the arrow between cards
constexpr float CHAIN_HEAD_H   = 42.0f;   // a card's buttons and filter box
constexpr float CHAIN_ROW_H    = 17.0f;
constexpr int   CHAIN_ROWS     = 7;

// One card of the signal chain bar: the instrument, an effect, or (last) the
// list of effects that can be added. Its rows show the entries that match
// the filter, starting at `scroll`; they're widgets for what fits, not for
// every parameter, as a plugin can have hundreds.
constexpr int CHAIN_ADD = -1;   // ChainCard::slot of the add card
struct ChainCard {
    int slot = CHAIN_ADD;                  // or AUTO_INSTRUMENT, or the k-th effect, as in AutoLane
    vst3::Plugin* plugin = nullptr;        // null on the add card; only valid while uid matches
    uint64_t uid = 0;
    std::vector<vst3::ParamInfo> entries;  // its parameters, or the effects to add (id unused)
    std::vector<int> matches;              // indices into entries
    std::string filter;
    int scroll = 0;
    float values[CHAIN_ROWS] = {};         // what the sliders show; read back every draw
    ui::Widget* widget = nullptr;

    const vst3::ParamInfo* row(int r) const {
        int i = scroll + r;
        return i >= 0 && i < (int)matches.size() ? &entries[matches[i]] : nullptr;
    }
    void scrollBy(int rows) {
        scroll = std::clamp(scroll + rows, 0, std::max(0, (int)matches.size() - CHAIN_ROWS));
    }
    void applyFilter() {
        auto lower = [](std::string t) { for (char& c : t) c = (char)std::tolower((unsigned char)c); return t; };
        std::string f = lower(filter);
        matches.clear();
        for (int i = 0; i < (int)entries.size(); i++)
            if (f.empty() || lower(entries[i].name).find(f) != std::string::npos) matches.push_back(i);
        scrollBy(0);
    }
};

// Everything the control panel edits lives here. Sliders hold pointers into
// `profile` and into g_tracks, so an App must not be moved or copied after
// buildUI(), and the track rows are rebuilt (tracksChanged) whenever g_tracks
// is resized or replaced.
struct App {
    AudioEngine& engine;
    ui::UI       ui;
    ui::Widget*  noteWindow = nullptr;
    ui::Widget*  trackList  = nullptr;   // holds one row per track
    bool         tracksChanged = true;   // rebuild the track rows before the next draw
    float        trackScroll = 0.0f;     // pixels of rows scrolled off the top
    std::vector<ui::Widget*> nameBoxes;  // per row: text box used while renaming
    int          renaming = -1;          // track whose name is being edited
    std::string  nameText;               // the name being typed
    int          deleteArmed = -1;       // track whose delete button was clicked once
    int          deleteArmedBefore = -1; // deleteArmed as it was before the current click

    // ---- Recordings on disk ----
    // Takes in a recordings/ folder that this session recorded or the loaded
    // project uses. Once no clip uses one any more it's deleted, unless
    // undo / redo could bring such a clip back or the project file as last
    // saved / loaded still uses it (that waits for the next save).
    std::set<std::string> recordings;
    std::set<std::string> savedRecordings;   // used by the project file on disk

    static bool isRecordingFile(const std::string& f) {
        return std::filesystem::path(f).parent_path().filename() == "recordings";
    }

    // Files the composition's clips play, and with `history` also those of
    // the clips in the undo / redo snapshots
    std::set<std::string> usedRecordings(bool history) {
        std::set<std::string> used;
        auto add = [&](int track, uint32_t id) {
            if (track < 0 || track >= (int)g_clips.size() || id >= g_clips[track].size()) return;
            used.insert(g_clips[track][id].file);
        };
        Canvas2D& c = gBeatOctCanvas;
        for (Event* e = c.beatEvents.get_first(); e; e = next(e))
            if (e->type == EV_AUDIO_START) add(e->profile, e->id);
        if (history)
            for (const auto* stack : {&c.undoStack, &c.redoStack})
                for (const Canvas2D::Snapshot& snap : *stack)
                    for (const Canvas2D::EventSnap& n : snap)
                        if (n.type == EV_AUDIO_START) add(n.profile, n.id);
        return used;
    }

    void pruneRecordings(bool history = true) {
        if (recordings.empty()) return;
        std::set<std::string> used = usedRecordings(history);
        for (auto it = recordings.begin(); it != recordings.end();) {
            if (used.count(*it) || savedRecordings.count(*it)) { ++it; continue; }
            std::error_code ec;
            if (std::filesystem::remove(*it, ec)) std::printf("Deleted unused recording %s\n", it->c_str());
            it = recordings.erase(it);
        }
    }

    // After saving or loading `path`: the files it uses are the protected ones
    void recordingsSaved() {
        savedRecordings.clear();
        for (const std::string& f : usedRecordings(false))
            if (isRecordingFile(f)) savedRecordings.insert(f);
        recordings.insert(savedRecordings.begin(), savedRecordings.end());
    }

    Profile     profile;                 // synth settings of the current track
    std::string freqText[3];             // percussion freq text boxes
    std::string pdPatchText;             // Pd patch name for the current track
    std::string vstInstText;             // VST3 instrument of the current track

    // The signal chain bar. Cards are rebuilt before drawing whenever the
    // current track's plugins changed (never from inside a widget callback).
    ui::Widget*  chainList = nullptr;     // holds one widget per card
    bool         chainOpen = false;
    // The animation stage replaces the note window while this is on
    bool         animView = false;
    anim::Scene  scene;
    std::vector<anim::PixelVertex> animFrame;   // reused every frame
    anim::Score animScore;                      // the notes, for ratio / vel / ... (rebuilt each frame)
    std::unordered_map<uint64_t, std::pair<int, int>> animOpenNotes;   // (track, id) -> its Note, until it ends
    std::string  animLabel;                     // the renderer keeps its char* until the frame is drawn

    // The animation editor: the selected shape and the inspector's text boxes
    enum AnimField { AF_NAME, AF_X, AF_Y, AF_ROTATION, AF_SCALE, AF_OPACITY,
                     AF_START, AF_END, AF_COLOUR, AF_CENTRE, AF_TRACK, AF_COUNT };
    struct AnimEdit {
        int selected = -1;
        bool mouseWasDown = false;
        bool dragging = false;     // moving the selected shape with the mouse
        glm::vec2 grab{0};         // the shape's position minus the mouse's, in stage units
        std::string fields[AF_COUNT];
        std::string status;        // the last problem, shown under the fields
        int added = 0;             // numbers new shapes' names
        // The keyframe strip under the stage
        int keyProp = -1;          // the selected key: which property (see animProp)...
        int keyIndex = -1;         // ...and which of its keys
        std::string keyValueText;  // the selected key's value, in the inspector
        bool rightWasDown = false;
        bool keyDragging = false;  // moving the selected key along the strip
        bool scrubbing = false;    // moving the playhead along the strip
        bool panning = false;      // right-dragging the strip
        float panFrom = 0;         // where the last pan step ended, in pixels
        // A point shape's Points tab
        int page = 0;              // 0: the Shape tab, 1: the Points tab
        std::string pointsText;    // how many points
        std::string pointFormula[2];                        // x(i), y(i)
        std::string pointEach[anim::kMaxEachPoints][2];     // each point's x, y
    } animEdit;
    int          chainFirst = 0;          // cards scrolled off the left
    std::vector<std::unique_ptr<ChainCard>> chainCards;
    uint64_t     chainArmed = 0;          // uid of the effect whose x was clicked once
    uint64_t     chainArmedBefore = 0;    // chainArmed before the current click

    explicit App(AudioEngine& e) : engine(e) {}
    App(const App&) = delete;
    App& operator=(const App&) = delete;

    Track& track() { return g_tracks[g_currentTrack]; }

    void sendProfile() {
        track().profile = profile;
        engine.setProfile(profile, g_currentTrack);
    }

    // Makes `index` the current track; every bound widget updates automatically.
    void selectTrack(int index) {
        if (index < 0 || index >= (int)g_tracks.size()) return;
        g_currentTrack = index;
        profile = track().profile;
        for (int k = 0; k < 3; k++) {
            char buf[32];
            std::snprintf(buf, sizeof buf, "%.2f", profile.settings[k].freq);
            freqText[k] = profile.settings[k].freq > 0.0f ? buf : "";
        }
        pdPatchText = track().pdPatch;
        vstInstText = track().vstInstrument;
        scrollToTrack(index);
    }

    void addTrack(TrackType type) {
        if ((int)g_tracks.size() >= MAX_TRACKS) return;
        int ofType = (int)std::count_if(g_tracks.begin(), g_tracks.end(),
                                        [type](const Track& t) { return t.type == type; });
        int index = (int)g_tracks.size();
        Track t = makeTrack(type, index, ofType);
        if (type == TrackType::Perc) t.pdPatch = freePercPatchName(g_tracks);
        g_tracks.push_back(t);
        engine.setProfile(t.profile, index);
        loadPatch(index);
        applyTrackGains();
        tracksChanged = true;
        selectTrack(index);
    }

    // Swaps two tracks: their rows, their notes and blips, and their Pd slots.
    void swapTracks(int a, int b) {
        if (a == b) return;
        gBeatOctCanvas.clearHistory();   // the snapshots' track numbers would be stale
        endAutoTakes();
        gBeatOctCanvas.picker = {};
        gBeatOctCanvas.autoEdit = {};
        std::swap(g_tracks[a], g_tracks[b]);
        auto remap = [a, b](int& t) { if (t == a) t = b; else if (t == b) t = a; };
        for (Event* e = gBeatOctCanvas.beatEvents.get_first(); e; e = next(e))
            remap(e->profile);
        remap(g_currentTrack);
        remap(gBeatOctCanvas.heldProfile);
        engine.pd.swapSlots(a, b);
        engine.swapTrackPlugins(a, b);
        {
            std::lock_guard<std::mutex> lock(g_clipsMutex);
            std::swap(g_clips[a], g_clips[b]);
        }
        {
            std::lock_guard<std::mutex> lock(g_automationMutex);
            std::swap(g_automation[a], g_automation[b]);
        }
        engine.setProfile(g_tracks[a].profile, a);
        engine.setProfile(g_tracks[b].profile, b);
        tracksChanged = true;
    }

    // Moves the current track up (-1) or down (+1) the list.
    void moveTrack(int dir) {
        int a = g_currentTrack, b = a + dir;
        if (b < 0 || b >= (int)g_tracks.size()) return;
        swapTracks(a, b);
        applyTrackGains();
        selectTrack(b);
    }

    // Deletes a track along with its notes and blips. The last track stays.
    void deleteTrack(int i) {
        int n = (int)g_tracks.size();
        if (n <= 1 || i < 0 || i >= n) return;
        Canvas2D& c = gBeatOctCanvas;
        c.clearHistory();   // the snapshots would hold this track's notes

        std::vector<Event*> removed;
        for (Event* e = c.beatEvents.get_first(); e; e = next(e)) {
            if (e->profile != i) continue;
            if (e->type == EV_PERC || e->type == EV_AUDIO_START || e->type == EV_AUDIO_END) {
                removed.push_back(e);
            } else if (e->type == EV_NOTE_START) {
                removed.push_back(e);
                Event* end = next(e);
                while (end && !(end->type == EV_NOTE_END && end->id == e->id)) end = next(end);
                if (end) removed.push_back(end);
            }
        }
        for (Event* e : removed) c.beatEvents.remove_event(e);
        c.forgetEvents(removed);
        if (c.heldProfile == i) {   // a note of this track was picked up with f / l
            c.heldProfile = -1;
            c.placing = c.dragging = false;
        }

        int select = g_currentTrack > i ? g_currentTrack - 1 : g_currentTrack;
        for (int k = i; k < n - 1; k++) swapTracks(k, k + 1);   // move it to the end...
        g_tracks.pop_back();                                     // ...and drop it
        engine.pd.setPatch(n - 1, "");
        engine.clearPlugins(n - 1);
        {
            std::lock_guard<std::mutex> lock(g_clipsMutex);
            g_clips[n - 1].clear();
        }
        {
            std::lock_guard<std::mutex> lock(g_automationMutex);
            g_automation[n - 1].clear();
        }
        applyTrackGains();
        tracksChanged = true;
        selectTrack(std::min(select, n - 2));
    }

    void startRename(int i) {
        if (i < 0 || i >= (int)nameBoxes.size()) return;
        renaming = i;
        nameText = g_tracks[i].name;
        ui.focused = nameBoxes[i];
    }

    void finishRename() {
        if (renaming >= 0 && renaming < (int)g_tracks.size() && !nameText.empty())
            g_tracks[renaming].name = nameText;
        renaming = -1;
    }

    // Loads track i's Pd patch, first writing the starter perc / audio patch
    // for a perc / audio track whose file doesn't exist yet.
    bool loadPatch(int i) {
        const Track& t = g_tracks[i];
        if (t.type == TrackType::Perc && !t.pdPatch.empty())
            engine.pd.ensurePercPatch(t.pdPatch, percVariant(t.pdPatch));
        if (t.type == TrackType::Audio && !t.pdPatch.empty())
            engine.pd.ensureAudioPatch(t.pdPatch);   // starter: tabreceive~ -> dac~
        return engine.pd.setPatch(i, t.pdPatch);
    }

    // Mute and solo leave the track out of the engine's final mix, so they
    // work whatever produces the sound (clips, Pd or a VST3 instrument):
    // while any track is soloed only soloed tracks are heard, and a muted
    // track never is.
    void applyTrackGains() {
        bool anySolo = std::any_of(g_tracks.begin(), g_tracks.end(),
                                   [](const Track& t) { return t.solo; });
        for (int i = 0; i < (int)g_tracks.size(); i++) {
            const Track& t = g_tracks[i];
            bool audible = !t.mute && (!anySolo || t.solo);
            // The gain is applied in the engine's mix, after the patch /
            // plugins, so Pd's [r $0-gain] stays at 0 dB (not applied twice)
            engine.pd.setGain(i, 0.0f);
            engine.setTrackGain(i, t.gainDb);
            engine.setTrackAudible(i, audible);
            // Armed audio tracks play the live input through themselves
            engine.setTrackMonitor(i, t.type == TrackType::Audio && t.armed);
        }
        for (int i = (int)g_tracks.size(); i < MAX_TRACKS; i++)   // slots of deleted tracks
            engine.setTrackMonitor(i, false);
    }

    // ---- Track list scrolling (only whole rows are shown) ----
    int visibleRows() const {
        return trackList ? (int)std::floor(trackList->screen.h / TRACK_ROW_H) : 0;
    }

    void scrollTracks(int rows) {
        int maxFirst = std::max(0, (int)g_tracks.size() - visibleRows());
        int first = std::clamp((int)std::lround(trackScroll / TRACK_ROW_H) + rows, 0, maxFirst);
        trackScroll = first * TRACK_ROW_H;
    }

    void scrollToTrack(int index) {
        int rows = visibleRows();
        if (rows <= 0) return;   // not laid out yet
        int first = (int)std::lround(trackScroll / TRACK_ROW_H);
        if (index < first)              first = index;
        else if (index >= first + rows) first = index - rows + 1;
        trackScroll = first * TRACK_ROW_H;
    }

    // Stores the typed patch name in the current track and loads it.
    void commitPdPatch() {
        track().pdPatch = pdPatchText;
        loadPatch(g_currentTrack);
    }

    void editPdPatch() {
        commitPdPatch();
        engine.pd.openEditor(g_currentTrack, pdPatchText);
    }

    // ---- VST3 ----
    // Loads track i's instrument and effects (keeping ones already loaded),
    // then applies any settings read from a file. Status goes to the status line.
    void loadPlugins(int i) {
        Track& t = g_tracks[i];
        std::string status;
        engine.setTuning(i, (vst3::TuningMode)t.tuning);
        engine.setInstrument(i, t.vstInstrument, status);
        engine.setEffects(i, splitNames(t.vstEffects), status);
        if (!t.instrumentState.empty()) engine.loadPluginState(engine.instrument(i), t.instrumentState);
        std::vector<vst3::Plugin*> fx = engine.effects(i);
        for (size_t k = 0; k < fx.size() && k < t.effectStates.size(); k++)
            engine.loadPluginState(fx[k], t.effectStates[k]);
        t.instrumentState.clear();
        t.effectStates.clear();
        if (!status.empty()) engine.pd.status = status;
    }

    void commitVstInstrument() {
        track().vstInstrument = vstInstText;
        loadPlugins(g_currentTrack);
    }

    // The Edit button opens the instrument's window, or closes it if it's open
    bool instrumentEditorOpen() {
        vst3::Plugin* p = engine.instrument(g_currentTrack);
        return p && p->editorOpen();
    }

    void editVstInstrument() {
        if (instrumentEditorOpen()) { engine.instrument(g_currentTrack)->closeEditor(); return; }
        commitVstInstrument();
        vst3::Plugin* p = engine.instrument(g_currentTrack);
        if (!p) { engine.pd.status = vstInstText.empty() ? "Type an instrument name first" : engine.pd.status; return; }
        if (!p->openEditor()) engine.pd.status = p->name() + " has no editor window";
    }

    // ---- Signal chain ----
    // Track t's effect list as saved, from what's really loaded
    void syncEffectNames(int t) {
        std::string names;
        for (vst3::Plugin* p : engine.effects(t))
            names += (names.empty() ? "" : ",") + p->query();
        g_tracks[t].vstEffects = names;
    }

    // Automation lanes name effects by position, so they move with them.
    // `to` gives an effect's new position, or -1 if it's gone. Call holding
    // g_automationMutex, along with changing the chain, so that the audio
    // thread never sends a lane to the wrong effect.
    template <class To>
    void remapLanes(int t, To to) {
        // Only effect lanes move; one whose effect is gone is dropped. Lanes
        // that aren't on an effect (the instrument, the track's gain) stay.
        constexpr int GONE = INT32_MIN;
        auto& lanes = g_automation[t];
        for (AutoLane& l : lanes)
            if (l.plugin >= 1) { int k = to(l.plugin); l.plugin = k < 0 ? GONE : k; }
        lanes.erase(std::remove_if(lanes.begin(), lanes.end(),
                                   [](const AutoLane& l) { return l.plugin == GONE; }), lanes.end());
        Track& tr = g_tracks[t];
        if (tr.autoPlugin >= 1) {
            tr.autoPlugin = to(tr.autoPlugin);
            if (tr.autoPlugin < 0) tr.autoPlugin = AUTO_VELOCITY;
        }
    }

    void beforeChainEdit() {
        endAutoTakes();
        gBeatOctCanvas.picker = {};
        gBeatOctCanvas.autoEdit = {};
    }

    void addEffect(const std::string& name) {
        std::string status;
        if (engine.addEffect(g_currentTrack, name, status)) {
            syncEffectNames(g_currentTrack);
            chainFirst = (int)chainCards.size();   // bring it into view (clamped before drawing)
        }
        engine.pd.status = status;
    }

    // k is the effect's position, from 1 as in AutoLane
    void removeEffect(int k) {
        beforeChainEdit();
        {
            std::lock_guard<std::mutex> lock(g_automationMutex);
            engine.removeEffect(g_currentTrack, k - 1);
            remapLanes(g_currentTrack, [k](int p) { return p == k ? -1 : p > k ? p - 1 : p; });
        }
        syncEffectNames(g_currentTrack);
    }

    // Swaps effects k and k + 1
    void swapWithNext(int k) {
        beforeChainEdit();
        {
            std::lock_guard<std::mutex> lock(g_automationMutex);
            engine.swapEffects(g_currentTrack, k - 1, k);
            remapLanes(g_currentTrack, [k](int p) { return p == k ? k + 1 : p == k + 1 ? k : p; });
        }
        syncEffectNames(g_currentTrack);
    }

    // Is this card still what's on the current track? It isn't between a
    // change of plugins and the next draw, which rebuilds the cards.
    bool cardLive(const ChainCard& c) {
        vst3::Plugin* p = engine.plugin(g_currentTrack, c.slot);
        return p && p->uid() == c.uid;
    }

    int chainFits() {
        return std::max(1, (int)((chainList->screen.w + CHAIN_CARD_GAP) / (CHAIN_CARD_W + CHAIN_CARD_GAP)));
    }
    void scrollChain(int cards) {
        int maxFirst = std::max(0, (int)chainCards.size() - chainFits());
        chainFirst = std::clamp(chainFirst + cards, 0, maxFirst);
    }

    // ---- Animation editor ----

    anim::Shape* animSelected() {
        int i = animEdit.selected;
        return i >= 0 && i < (int)scene.shapes.size() ? &scene.shapes[i] : nullptr;
    }

    static std::string beatText(double b) {
        if (!std::isfinite(b)) return "";
        char buf[32];
        std::snprintf(buf, sizeof buf, "%g", b);
        return buf;
    }

    // Fills the inspector from the selected shape.
    void animLoadFields() {
        auto& f = animEdit.fields;
        const anim::Shape* s = animSelected();
        if (!s) { for (auto& x : f) x.clear(); return; }
        f[AF_NAME] = s->name;
        f[AF_X] = s->x.source();
        f[AF_Y] = s->y.source();
        f[AF_ROTATION] = s->rotation.source();
        f[AF_SCALE] = s->scale.source();
        f[AF_OPACITY] = s->opacity.source();
        f[AF_START] = beatText(s->startBeat);
        f[AF_END] = beatText(s->endBeat);
        bool same = true;
        for (const anim::ShapeVertex& v : s->outline) same &= v.colour == s->outline[0].colour;
        f[AF_COLOUR] = s->isPointShape() ? anim::formatColour(s->fill)
                     : s->outline.empty() ? "" : same ? anim::formatColour(s->outline[0].colour) : "mixed";
        animEdit.pointsText = std::to_string(s->pointCount);
        animEdit.pointFormula[0] = s->pointX.source();
        animEdit.pointFormula[1] = s->pointY.source();
        for (int k = 0; k < anim::kMaxEachPoints; k++)
            for (int a = 0; a < 2; a++) {
                const auto& list = a ? s->eachY : s->eachX;
                animEdit.pointEach[k][a] = s->eachPoint && k < (int)list.size() ? list[k].source() : "";
            }
        f[AF_CENTRE] = s->centreColour ? anim::formatColour(*s->centreColour) : "";
        f[AF_TRACK] = s->track > 0 ? std::to_string(s->track) : "";
    }

    void animSelect(int i) {
        animEdit.selected = i;
        if (!animPointShape()) animEdit.page = 0;
        animEdit.dragging = false;
        animEdit.status.clear();
        animLoadFields();
        animSelectKey(-1, -1);
    }

    // ---- Keyframes ----

    // The properties that can have keys, in the strip's order
    static constexpr int ANIM_PROPS = 5;
    static const char* animPropName(int i) {
        static const char* names[ANIM_PROPS] = {"x", "y", "rotation", "scale", "opacity"};
        return names[i];
    }
    static anim::Property& animProp(anim::Shape& s, int i) {
        switch (i) {
            case 0:  return s.x;
            case 1:  return s.y;
            case 2:  return s.rotation;
            case 3:  return s.scale;
            default: return s.opacity;
        }
    }

    static std::string trimmed(const std::string& t) {
        size_t a = t.find_first_not_of(' '), b = t.find_last_not_of(' ');
        return a == std::string::npos ? "" : t.substr(a, b - a + 1);
    }
    static double round3(double v) { return std::round(v * 1000.0) / 1000.0 + 0.0; }   // finer than a pixel

    // Whether dragging (or typing a key value) can set this property: it is a
    // plain number, or just `key`.
    static bool settableByHand(const anim::Property& p) {
        return p.isConstant() || trimmed(p.source()) == "key";
    }
    // Sets the property's value at `beat`: a number is replaced, and `key`
    // gets a keyframe there (auto-key).
    static void setByHand(anim::Property& p, double beat, double v) {
        v = round3(v);
        if (p.isConstant()) {
            char buf[32];
            std::snprintf(buf, sizeof buf, "%g", v);
            p.set(buf);
        } else {
            p.setKey(beat, v);
        }
    }

    const anim::Keyframe* animSelectedKey() {
        anim::Shape* s = animSelected();
        if (!s || animEdit.keyProp < 0 || animEdit.keyProp >= ANIM_PROPS) return nullptr;
        const auto& keys = animProp(*s, animEdit.keyProp).keys();
        return animEdit.keyIndex >= 0 && animEdit.keyIndex < (int)keys.size() ? &keys[animEdit.keyIndex] : nullptr;
    }

    void animSelectKey(int prop, int index) {
        animEdit.keyProp = prop;
        animEdit.keyIndex = index;
        const anim::Keyframe* k = animSelectedKey();
        char buf[32] = "";
        if (k) std::snprintf(buf, sizeof buf, "%g", k->value);
        animEdit.keyValueText = buf;
    }

    // The Key button: a keyframe at the playhead with the value shown now.
    // A plain number turns into `key`, so it follows its keys from here on.
    void animKeyProperty(int prop) {
        anim::Shape* s = animSelected();
        if (!s) return;
        anim::Property& p = animProp(*s, prop);
        const double beat = std::max(0.0f, calc_beat(playhead_time));
        double v = p.usesKey() ? p.keyValue(beat) : p.value(animMoment(), beat - s->startBeat, s->track);
        if (!std::isfinite(v)) v = 0;
        const bool wasNumber = p.isConstant();
        const int k = p.setKey(beat, round3(v));
        if (wasNumber) p.set("key");
        animLoadFields();
        animSelectKey(prop, k);
        animEdit.status = p.usesKey() ? ""
            : std::string(animPropName(prop)) + " doesn't use its keys: put key in its expression";
    }

    void animCommitKeyValue() {
        anim::Shape* s = animSelected();
        if (!s || !animSelectedKey()) return;
        Expr e;
        if (!e.compile(animEdit.keyValueText, {})) { animEdit.status = "Key value: " + e.error(); return; }
        animProp(*s, animEdit.keyProp).setKeyValue(animEdit.keyIndex, e.eval(nullptr));
        animEdit.status.clear();
        animSelectKey(animEdit.keyProp, animEdit.keyIndex);
    }

    void animCycleEase() {
        anim::Shape* s = animSelected();
        if (const anim::Keyframe* k = animSelectedKey())
            animProp(*s, animEdit.keyProp).setKeyEase(animEdit.keyIndex, anim::nextEase(k->ease));
    }

    // Del: the selected key if there is one, otherwise the shape.
    void animDelete() {
        anim::Shape* s = animSelected();
        const anim::Keyframe* k = animSelectedKey();
        if (!s || !k) { animDeleteSelected(); return; }
        anim::Property& p = animProp(*s, animEdit.keyProp);
        const double last = k->value;
        p.removeKey(animEdit.keyIndex);
        // Just `key` with no keys left would jump to 0: keep the last value instead
        if (p.keys().empty() && trimmed(p.source()) == "key") {
            char buf[32];
            std::snprintf(buf, sizeof buf, "%g", last);
            p.set(buf);
            animLoadFields();
        }
        animSelectKey(-1, -1);
    }

    static void animSeek(double beat) {
        playhead_time = loop_start_time = calc_time((float)std::max(0.0, beat));
        seek_triggered = true;
    }

    // The score as expressions see it, at the playhead. Walks the events
    // (a few thousand at most) into per-track note lists, reusing their memory.
    anim::Moment animMoment() {
        for (anim::TrackNotes& t : animScore.tracks) t.notes.clear();
        animScore.tracks.resize(std::min((int)g_tracks.size(), anim::kScoreTracks));
        animOpenNotes.clear();
        const int nTracks = (int)animScore.tracks.size();
        for (Event* e = gBeatOctCanvas.beatEvents.get_first(); e; e = next(e)) {
            const int t = e->profile;
            if (t < 0 || t >= nTracks) continue;
            auto& notes = animScore.tracks[t].notes;
            const uint64_t key = (uint64_t)(uint32_t)t << 32 | e->id;
            if (e->type == EV_NOTE_START) {
                // A note without a pitch (0/0) is silent and never drawn: leave it out,
                // or it would hold ratio / vel while nothing is heard
                if (e->ratio.num == 0 || e->ratio.den == 0) continue;
                const double ratio = (double)e->ratio.num / e->ratio.den;
                notes.push_back({e->beat, e->beat, ratio, gainDbToVelocity(e->gainDb)});
                animOpenNotes[key] = {t, (int)notes.size() - 1};
            } else if (e->type == EV_NOTE_END) {
                auto it = animOpenNotes.find(key);
                if (it == animOpenNotes.end()) continue;
                notes[it->second.second].end = e->beat;
                animOpenNotes.erase(it);
            } else if (e->type == EV_PERC) {
                notes.push_back({e->beat, e->beat, 1.0, gainDbToVelocity(e->gainDb)});
            }
        }
        animScore.finish();
        return anim::Moment(std::max(0.0f, calc_beat(playhead_time)), playhead_time, &animScore);
    }

    // Where the keyframe strip under the stage puts things, in y-up pixels.
    // Rows are the keyable properties, under a header of beat numbers.
    // Time runs along it exactly as in the note window: it uses the canvas's
    // own view (x0: seconds at the left edge, sx: pixels per second), so
    // scrolling or zooming either one moves both, and switching views keeps
    // the same place in the song.
    struct AnimStrip {
        static constexpr float LABEL_W = 74, ROW_H = 16, HEADER_H = 18;
        static constexpr float TOTAL_H = HEADER_H + ROW_H * ANIM_PROPS + 6;
        anim::Box box;
        float x0() const { return box.x + LABEL_W; }
        float x1() const { return box.x + box.w - 10; }
        float xOfTime(double t) const { return x0() + (float)(t - gBeatOctCanvas.x0) * gBeatOctCanvas.sx; }
        double timeAt(float px) const { return gBeatOctCanvas.x0 + (px - x0()) / gBeatOctCanvas.sx; }
        float xOf(double b) const { return xOfTime(calc_time((float)b)); }
        double beatAt(float px) const { return calc_beat((float)std::max(0.0, timeAt(px))); }
        bool visible(float x) const { return x >= x0() - 0.5f && x <= x1() + 0.5f; }
        float rowTop(int r) const { return box.y + box.h - HEADER_H - r * ROW_H; }
        int rowAt(float py) const {
            for (int r = 0; r < ANIM_PROPS; r++)
                if (py <= rowTop(r) && py > rowTop(r) - ROW_H) return r;
            return -1;
        }
        bool contains(float px, float py) const {
            return px >= box.x && px <= box.x + box.w && py >= box.y && py <= box.y + box.h;
        }
    };

    // The animation view, in the note window's place: the stage, and the
    // selected shape's keyframes under it. Handles the mouse there too.
    void drawAnimView(VulkanRenderer& r, const CurrentBox& nw, Vec2 hover, int click,
                      const std::vector<char>& pressedKeys, int dx, int dy) {
        AnimEdit& ed = animEdit;
        auto& labels = gBeatOctCanvas.laneLabels;   // keeps the strings the renderer points at
        labels.clear();                             // (the canvas normally does this)

        const anim::Box area{nw.x1, nw.y1, nw.x2 - nw.x1, nw.y2 - nw.y1};
        AnimStrip strip;
        strip.box = {area.x, area.y, area.w, AnimStrip::TOTAL_H};
        const anim::Box stageArea{area.x, area.y + AnimStrip::TOTAL_H, area.w, area.h - AnimStrip::TOTAL_H};
        const anim::Box stage = anim::fitStage(stageArea, scene.aspect);

        // `click` is 1 / 2 while the left / right button is held (off the
        // widgets); `hover` is y-up, and -1 off the note window.
        const bool down = click == 1, rdown = click == 2;
        const bool pressed = down && !ed.mouseWasDown, rpressed = rdown && !ed.rightWasDown;
        ed.mouseWasDown = down;
        ed.rightWasDown = rdown;
        const bool shift = SDL_GetModState() & KMOD_SHIFT;
        auto hasKey = [&pressedKeys](char c) {
            return std::find(pressedKeys.begin(), pressedKeys.end(), c) != pressedKeys.end();
        };
        Canvas2D& canvas = gBeatOctCanvas;
        // To the composition's divisions (or whole beats), as p does; Shift: exactly
        auto snap = [shift, &canvas](double b) {
            b = std::max(0.0, b);
            return shift ? b : (double)canvas.snapToDivision((float)b);
        };
        const bool inStrip = strip.contains(hover.x, hover.y);
        const bool onStage = hover.x >= stage.x && hover.x <= stage.x + stage.w &&
                             hover.y >= stage.y && hover.y <= stage.y + stage.h;
        anim::Shape* sel = animSelected();

        double beat = calc_beat(playhead_time);

        // ---- Strip: scroll (wheel, right-drag) and zoom (Ctrl + wheel), in time ----
        if (inStrip && (dx != 0 || dy != 0)) {
            if (hasKey('~')) {   // zoom about the cursor
                const double tc = strip.timeAt(hover.x);
                const float before = canvas.sx;
                canvas.sx = std::clamp(canvas.sx * std::pow(1.15f, (float)(dx + dy) / 15.0f), 2.0f, 20000.0f);
                canvas.x0 = (float)(tc - (tc - canvas.x0) * before / canvas.sx);
            } else {
                canvas.x0 -= 3.0f * (float)(dx + dy) / canvas.sx;   // about 45 px a notch
            }
        }
        if (rdown && ed.panning && hover.x >= 0) {
            canvas.x0 -= (hover.x - ed.panFrom) / canvas.sx;
            ed.panFrom = hover.x;
        }
        if (!rdown) ed.panning = false;

        // ---- Strip: s / x add / remove divisions, as over the notes ----
        if (inStrip && (hasKey('s') || hasKey('x'))) {
            const float at = canvas.snapToDivision((float)std::max(0.0, strip.beatAt(hover.x)));
            if (hasKey('s')) {
                // First press marks one end, second press splits the span into `Split size` divisions
                if (canvas.split_start < 0.0f) {
                    canvas.split_start = at;
                } else {
                    const int n = std::atoi(g_settings.split.c_str());
                    if (n < 2) {
                        ed.status = "Set Split size (top panel) to 2 or more to divide beats";
                    } else {
                        canvas.pushUndo();
                        canvas.insertSplit(canvas.split_start, at, n);
                    }
                    canvas.split_start = -1.0f;
                }
            }
            if (hasKey('x')) {
                if (Event* e = findBeatEv(canvas.beatEvents.root, at)) {
                    canvas.pushUndo();
                    canvas.beatEvents.remove_event(e);
                }
            }
        }

        // ---- Strip: select / move / re-ease keys, or move the playhead ----
        auto keyUnder = [&](int row, float px) {
            if (!sel || row < 0) return -1;
            const auto& keys = animProp(*sel, row).keys();
            int best = -1;
            float bestDist = 6;
            for (int i = 0; i < (int)keys.size(); i++) {
                float d = std::fabs(strip.xOf(keys[i].beat) - px);
                if (d <= bestDist) { best = i; bestDist = d; }
            }
            return best;
        };
        if ((pressed || rpressed) && inStrip) {
            const int row = strip.rowAt(hover.y);
            const int k = keyUnder(row, hover.x);
            if (k >= 0) {
                animSelectKey(row, k);
                if (rpressed) animCycleEase();
                else {
                    ed.keyDragging = true;
                    animSeek(animProp(*sel, row).keys()[k].beat);   // the stage shows the key's pose
                }
            } else if (pressed) {
                animSelectKey(-1, -1);
                ed.scrubbing = true;
                animSeek(snap(strip.beatAt(hover.x)));
            } else {   // right-drag on empty strip: pan
                ed.panning = true;
                ed.panFrom = hover.x;
            }
        } else if (down && ed.keyDragging && hover.x >= 0 && sel && animSelectedKey()) {
            const double b = snap(strip.beatAt(hover.x));
            anim::Property& p = animProp(*sel, ed.keyProp);
            if (std::fabs(p.keys()[ed.keyIndex].beat - b) >= anim::Property::kSameBeat &&
                p.moveKey(ed.keyIndex, b))   // refused if another key is there
                animSeek(b);
        } else if (down && ed.scrubbing && hover.x >= 0) {
            animSeek(snap(strip.beatAt(hover.x)));
        }
        if (!down) ed.keyDragging = ed.scrubbing = false;
        beat = calc_beat(playhead_time);   // after any seeking

        // Everything expressions read at this moment, the notes included
        const anim::Moment now = animMoment();

        // ---- Stage: select a shape, and drag it ----
        if (pressed && onStage) {
            animSelect(anim::hitTest(scene, stage, now, hover.x, hover.y));
            sel = animSelected();
            if (sel) {
                if (settableByHand(sel->x) && settableByHand(sel->y)) {
                    ed.dragging = true;
                    const double age = beat - sel->startBeat;
                    const glm::vec2 pos{sel->x.value(now, age, sel->track), sel->y.value(now, age, sel->track)};
                    ed.grab = pos - anim::toStage(stage, hover.x, hover.y);
                } else {
                    ed.status = "x or y is an expression: to drag the shape, make them numbers or key";
                }
            }
        } else if (down && ed.dragging && hover.x >= 0 && sel) {
            const glm::vec2 p = anim::toStage(stage, hover.x, hover.y) + ed.grab;
            setByHand(sel->x, std::max(0.0, beat), p.x);
            setByHand(sel->y, std::max(0.0, beat), p.y);
            ed.fields[AF_X] = sel->x.source();
            ed.fields[AF_Y] = sel->y.source();
            if (ed.keyProp == 0 || ed.keyProp == 1) animSelectKey(ed.keyProp, ed.keyIndex);   // its value changed
        }
        if (!down) ed.dragging = false;

        // ---- The stage ----
        animFrame.clear();
        anim::buildFrame(scene, stage, now, animFrame);
        if (sel) anim::buildOutline(*sel, stage, now, 2.0f, {1.0f, 1.0f, 0.26f, 1.0f}, animFrame);
        for (const anim::PixelVertex& v : animFrame) r.addVertex(v.x, v.y, v.colour);
        const glm::vec4 grey(0.7f, 0.7f, 0.7f, 1.0f);
        char buf[64];
        std::snprintf(buf, sizeof buf, "beat %.2f   %.2f s", beat, (double)playhead_time);
        animLabel = buf;
        r.addText(animLabel.c_str(), stageArea.x + 8, stageArea.y + stageArea.h - 20, 13.0f, grey);
        if (scene.shapes.empty())
            r.addText("Add a shape with the buttons on the right", stage.x + stage.w / 2 - 150,
                      stage.y + stage.h / 2, 15.0f, glm::vec4(0.6f, 0.6f, 0.6f, 1.0f));

        // ---- The strip ----
        const anim::Box& sb = strip.box;
        // (The swapchain is sRGB: these linear values show about twice as bright)
        r.addRect(sb.x, sb.y, sb.w, sb.h, 0.008f, 0.008f, 0.01f);
        const float rowsTop = strip.rowTop(0), rowsBottom = strip.rowTop(ANIM_PROPS - 1) - AnimStrip::ROW_H;
        const float rowsH = rowsTop - rowsBottom;
        // A horizontal stretch, cut to the visible part of the strip
        auto span = [&](float xa, float xb, float y, float h, float cr, float cg, float cb) {
            xa = std::max(xa, strip.x0());
            xb = std::min(xb, strip.x1());
            if (xb > xa) r.addRect(xa, y, xb - xa, h, cr, cg, cb);
        };
        const double bA = strip.beatAt(strip.x0()), bB = strip.beatAt(strip.x1());
        if (sel && sel->endBeat > bA && sel->startBeat < bB)   // where the shape is on stage
            span(std::isfinite(sel->startBeat) ? strip.xOf(sel->startBeat) : strip.x0(),
                 std::isfinite(sel->endBeat) ? strip.xOf(sel->endBeat) : strip.x1(),
                 rowsBottom, rowsH, 0.025f, 0.025f, 0.04f);

        // Beat lines, brighter on bars of 4. Zoomed out, only every 2nd / 4th / ...
        // beat gets one, and numbers stay ~40 px apart.
        const double pxPerBeat = (strip.x1() - strip.x0()) / std::max(1e-6, bB - bA);
        int every = 1, lineEvery = 1;
        while (every * pxPerBeat < 40 && every < (1 << 20)) every *= 2;
        while (lineEvery * pxPerBeat < 6 && lineEvery < (1 << 20)) lineEvery *= 2;
        for (long b = (long)std::ceil(bA); b <= (long)std::floor(bB); b++) {
            if (b % lineEvery) continue;
            const float x = strip.xOf((double)b);
            const float c = b % 4 == 0 ? 0.12f : 0.05f;
            r.addRect(x, rowsBottom, 1, rowsH, c, c, c);
            if (b % every == 0) {
                labels.push_back(std::to_string(b));
                r.addText(labels.back().c_str(), x + 2, rowsTop + 3, 12.0f, grey);
            }
        }
        // The composition's divisions (s in either view), in the notes' rhythm-line colour
        if (pxPerBeat >= 12) {
            Event* e = canvas.beatEvents.get_first();
            if (e && e->type != EV_BEAT) e = next_type(e, EV_BEAT);
            for (; e; e = next_type(e, EV_BEAT)) {
                const float x = strip.xOfTime(e->time);
                if (!strip.visible(x)) continue;
                r.addRect(x, rowsBottom, 1, rowsH, 0.07f, 0.07f, 0.14f);
                // The notes' rhythm line with its notches (which division it is), its
                // top at the top of the header; clipped to the strip
                canvas.drawRhythmLine(e, {x, rowsTop + 1}, {e->beatL, e->beatR}, r,
                                      {strip.x0(), sb.y + sb.h}, {strip.x1(), sb.y});
            }
        }
        // Where a click would land, and the first end of a split being made with s
        if (inStrip && !ed.keyDragging) {
            const float x = strip.xOf(snap(strip.beatAt(hover.x)));
            if (strip.visible(x)) r.addRect(x, rowsBottom, 1, rowsH, 0.2f, 0.2f, 0.2f);
        }
        if (canvas.split_start >= 0.0f) {
            const float x = strip.xOf(canvas.split_start);
            if (strip.visible(x)) r.addRect(x, rowsBottom, 1, rowsH + 14, 0.6f, 0.45f, 0.1f);
        }

        for (int row = 0; row < ANIM_PROPS; row++) {
            const float cy = strip.rowTop(row) - AnimStrip::ROW_H / 2;
            const bool keyed = sel && animProp(*sel, row).usesKey();
            const float lc = keyed ? 0.9f : 0.45f;
            r.addText(animPropName(row), sb.x + 8, cy - 5, 12.0f, glm::vec4(lc, lc, lc, 1.0f));
            if (!sel) continue;
            const auto& keys = animProp(*sel, row).keys();
            // Between keys, a line coloured by the ease: smooth blue, linear grey, hold orange
            for (size_t i = 0; i + 1 < keys.size(); i++) {
                const glm::vec3 c = keys[i].ease == anim::Ease::Smooth ? glm::vec3(0.35f, 0.55f, 1.0f)
                                  : keys[i].ease == anim::Ease::Linear ? glm::vec3(0.6f, 0.6f, 0.6f)
                                                                       : glm::vec3(1.0f, 0.6f, 0.2f);
                span(strip.xOf(keys[i].beat), strip.xOf(keys[i + 1].beat), cy - 1, 2, c.r, c.g, c.b);
            }
            for (int i = 0; i < (int)keys.size(); i++) {
                const float x = strip.xOf(keys[i].beat);
                if (!strip.visible(x)) continue;
                const bool chosen = row == ed.keyProp && i == ed.keyIndex;
                const glm::vec3 c = chosen ? glm::vec3(1.0f, 1.0f, 0.26f) : glm::vec3(0.95f, 0.95f, 0.95f);
                r.addTriangle(x - 5, cy, x, cy + 5, x + 5, cy, c.r, c.g, c.b);   // a diamond
                r.addTriangle(x - 5, cy, x, cy - 5, x + 5, cy, c.r, c.g, c.b);
            }
        }
        const float px = strip.xOf(beat);
        if (strip.visible(px)) r.addRect(px, rowsBottom, 2, rowsH + 14, 0.9f, 0.1f, 0.1f);
        if (!sel)
            r.addText("Select a shape to see its keyframes", strip.x0() + 8, rowsBottom + 30, 13.0f, grey);
    }

    // A text box was committed: apply it to the selected shape.
    void animCommitField(int field) {
        anim::Shape* s = animSelected();
        if (!s) return;
        const std::string& text = animEdit.fields[field];
        static const char* names[AF_COUNT] = {"Name", "x", "y", "Rotation", "Scale", "Opacity",
                                              "Start beat", "End beat", "Colour", "Centre colour", "Track"};
        std::string err;
        switch (field) {
            case AF_NAME: s->name = text; break;
            case AF_X: case AF_Y: case AF_ROTATION: case AF_SCALE: case AF_OPACITY: {
                anim::Property& p = field == AF_X ? s->x : field == AF_Y ? s->y : field == AF_ROTATION ? s->rotation
                                  : field == AF_SCALE ? s->scale : s->opacity;
                if (!p.set(text)) err = p.error();
                break;
            }
            case AF_START: case AF_END: {
                // A number, or anything constant ("4 * 8"); empty for no limit
                double v = field == AF_START ? -INFINITY : INFINITY;
                if (text.find_first_not_of(' ') != std::string::npos) {
                    Expr e;
                    if (!e.compile(text, {})) { err = e.error(); break; }
                    v = e.eval(nullptr);
                }
                (field == AF_START ? s->startBeat : s->endBeat) = v;
                break;
            }
            case AF_COLOUR: {
                if (text == "mixed") break;   // the corners keep their own colours
                glm::vec4 c;
                if (!anim::parseColour(text, c)) { err = "use #rrggbb, #rrggbbaa or r g b a (0 to 1)"; break; }
                if (s->isPointShape()) s->fill = c;
                for (anim::ShapeVertex& v : s->outline) v.colour = c;
                break;
            }
            case AF_TRACK: {
                // A track number; empty (or 0) for none
                char* end = nullptr;
                const long t = text.find_first_not_of(' ') == std::string::npos ? 0 : std::strtol(text.c_str(), &end, 10);
                if (end && (*end != '\0' || t < 0 || t > anim::kScoreTracks))
                    err = "a track number, 1 to " + std::to_string(anim::kScoreTracks) + ", or empty for none";
                else
                    s->track = (int)t;
                break;
            }
            case AF_CENTRE: {
                glm::vec4 c;
                if (text.find_first_not_of(' ') == std::string::npos) s->centreColour.reset();
                else if (anim::parseColour(text, c)) s->centreColour = c;
                else err = "use #rrggbb, #rrggbbaa or r g b a (0 to 1), or empty for the corners' average";
                break;
            }
        }
        animEdit.status = err.empty() ? "" : std::string(names[field]) + ": " + err;
        if (err.empty()) {
            animLoadFields();
            // ratio, vel, ... without a number follow the shape's Track
            bool own = false;
            for (int i = 0; i < ANIM_PROPS; i++) own |= animProp(*s, i).usesOwnTrack();
            if (own && s->track == 0)
                animEdit.status = "ratio, vel, held, ... follow the shape's Track: set it, or name one (vel2)";
        }   // shows the value as stored; a bad one stays to be fixed
    }

    // New shapes appear at the playhead, in the middle of the stage.
    void animAddShape(int kind) {
        static const char* kinds[] = {"triangle", "square", "hexagon", "circle", "points"};
        static const glm::vec4 colours[] = {{0.95f, 0.35f, 0.35f, 1}, {0.35f, 0.75f, 0.95f, 1},
                                            {0.95f, 0.8f, 0.3f, 1},  {0.6f, 0.9f, 0.5f, 1}};
        const glm::vec4& c = colours[animEdit.added % 4];
        std::string name = std::string(kinds[kind]) + " " + std::to_string(++animEdit.added);
        // Points: a 10-pointed star to start from
        anim::Shape s = kind == 4 ? anim::pointShape(name, 10, "0.4 * (1 - 0.5*(i % 2)) * cos(tau*i/n + pi/2)",
                                                     "0.4 * (1 - 0.5*(i % 2)) * sin(tau*i/n + pi/2)", c)
                      : kind == 1 ? anim::rectangle(name, 0.5f, 0.5f, c)
                      : anim::regularPolygon(name, kind == 0 ? 3 : kind == 2 ? 6 : 48, 0.3f, c, c);
        if (kind == 0) s.rotation = "pi / 2";   // point up
        s.centreColour.reset();
        s.startBeat = std::max(0.0f, calc_beat(playhead_time));
        scene.shapes.push_back(std::move(s));
        animSelect((int)scene.shapes.size() - 1);
    }

    // ---- A point shape's Points tab ----
    anim::Shape* animPointShape() {
        anim::Shape* s = animSelected();
        return s && s->isPointShape() ? s : nullptr;
    }

    void animCommitPointCount() {
        anim::Shape* s = animPointShape();
        if (!s) return;
        char* end = nullptr;
        const long n = std::strtol(animEdit.pointsText.c_str(), &end, 10);
        if (end == animEdit.pointsText.c_str() || *end != '\0' || n < 3 || n > anim::kMaxPoints) {
            animEdit.status = "Points: a whole number, 3 to " + std::to_string(anim::kMaxPoints);
            return;
        }
        const bool wasEach = s->eachPoint;
        anim::setPointCount(*s, (int)n, animMoment());
        animEdit.status = wasEach && !s->eachPoint
            ? "Over " + std::to_string(anim::kMaxEachPoints) + " points: back to the formula" : "";
        animLoadFields();
    }

    void animToggleEachPoint() {
        anim::Shape* s = animPointShape();
        if (!s) return;
        if (!anim::setEachPoint(*s, !s->eachPoint, animMoment())) {
            animEdit.status = "Each point its own x / y needs " + std::to_string(anim::kMaxEachPoints) +
                              " points or fewer";
            return;
        }
        animEdit.status = "";
        animLoadFields();
    }

    // k: the point, or -1 for the formula; axis 0: x, 1: y
    void animCommitPointExpr(int k, int axis) {
        anim::Shape* s = animPointShape();
        if (!s) return;
        anim::Property* p = nullptr;
        std::string text;
        if (k < 0) {
            p = axis ? &s->pointY : &s->pointX;
            text = animEdit.pointFormula[axis];
        } else {
            auto& list = axis ? s->eachY : s->eachX;
            if (!s->eachPoint || k >= (int)list.size()) return;
            p = &list[k];
            text = animEdit.pointEach[k][axis];
        }
        if (!p->set(text)) {
            animEdit.status = (k < 0 ? std::string(axis ? "y(i)" : "x(i)")
                                     : "Point " + std::to_string(k) + (axis ? " y" : " x")) + ": " + p->error();
            return;
        }
        animEdit.status = p->usesOwnTrack() && s->track == 0
            ? "ratio, vel, held, ... follow the shape's Track: set it, or name one (vel2)" : "";
        animLoadFields();
    }

    void animToggleFillRule() {
        if (anim::Shape* s = animPointShape())
            s->fillRule = s->fillRule == anim::FillRule::NonZero ? anim::FillRule::EvenOdd : anim::FillRule::NonZero;
    }

    void animDeleteSelected() {   // the shape
        if (!animSelected()) return;
        scene.shapes.erase(scene.shapes.begin() + animEdit.selected);
        animSelect(-1);
    }

    void animAddDemo() {
        for (anim::Shape& s : anim::demoScene().shapes) scene.shapes.push_back(std::move(s));
        animSelect(-1);
    }

    void toggleChain() {
        chainOpen = !chainOpen;
        // The track list changes height: keep the current track in view
        ui.layout(ui.root.screen.w, ui.root.screen.h);
        scrollToTrack(g_currentTrack);
        scrollTracks(0);
    }

    // The wheel over the bar: a card's rows scroll under the cursor; over
    // anything else, or with Shift or a sideways wheel, the chain does.
    bool chainWheel(float x, float y, int steps, int sideways, bool shift) {
        if (!chainOpen || !chainList->parent->screen.contains(x, y)) return false;
        if (ui.dragging) return true;   // the held row would become another parameter
        if (sideways) { scrollChain(sideways); return true; }
        if (!shift)
            for (auto& c : chainCards)
                if (c->widget && c->widget->visible() && c->widget->screen.contains(x, y) &&
                    y >= c->widget->screen.y + CHAIN_HEAD_H) {
                    c->scrollBy(steps * 2);
                    return true;
                }
        scrollChain(steps);
        return true;
    }

    void cycleTuning() {
        track().tuning = (track().tuning + 1) % vst3::TUNING_MODES;
        engine.setTuning(g_currentTrack, (vst3::TuningMode)track().tuning);
    }

    // Copies every plugin's settings into its track, for saving
    void collectPluginStates() {
        for (int i = 0; i < (int)g_tracks.size(); i++) {
            Track& t = g_tracks[i];
            t.instrumentState.clear();
            t.effectStates.clear();
            if (vst3::Plugin* p = engine.instrument(i)) t.instrumentState = p->saveState();
            for (vst3::Plugin* p : engine.effects(i)) t.effectStates.push_back(p->saveState());
        }
    }

    // Pushes every track's settings to the engine, and unloads the Pd slots
    // of tracks that no longer exist.
    void syncEngine() {
        int loaded = 0, failed = 0;
        for (int i = 0; i < MAX_TRACKS; i++) {
            if (i < (int)g_tracks.size()) {
                const Track& t = g_tracks[i];
                engine.setProfile(t.profile, i);
                bool ok = loadPatch(i);
                if (!t.pdPatch.empty()) (ok ? loaded : failed)++;
            } else {
                engine.pd.setPatch(i, "");
                engine.clearPlugins(i);
            }
        }
        applyTrackGains();
        std::string pdStatus = std::to_string(loaded) + " Pd patch(es) loaded" +
                               (failed ? ", " + std::to_string(failed) + " missing" : "");
        engine.pd.status.clear();
        for (int i = 0; i < (int)g_tracks.size(); i++) loadPlugins(i);
        // A plugin that failed to load says so; otherwise report the patches
        if (engine.pd.status.empty() || engine.pd.status.rfind("Track ", 0) == 0) engine.pd.status = pdStatus;
    }

    bool playing = false;   // transport state, shared with the main loop

    // Sends the engine the song and where to play it from. A take's passes
    // must all start where it did, so while recording a loop goes back there.
    void sendPosition() {
        engine.setEvents(&gBeatOctCanvas.beatEvents);
        engine.resetSampleCounter(calc_beat(playhead_time), calc_beat(recording ? playhead_time : loop_start_time),
                                  loop_end < 0.0f ? -1.0 : (double)calc_beat(loop_end));
    }

    void startPlayback() {
        startRecordingIfArmed();
        sendPosition();
        engine.setPlayState(true);
        playing = true;
    }

    // Pauses: the playhead stays where it got to, and playing resumes there
    void stopPlayback() {
        playhead_time = calc_time((float)engine.playheadBeat());
        engine.setPlayState(false);
        stopRecording();
        playing = false;
    }

    // Renders from the playhead to the last note / blip / clip, offline,
    // through the same engine path as playback.
    void exportWav() {
        if (playing) stopPlayback();
        float endBeat = 0.0f;
        for (Event* e = gBeatOctCanvas.beatEvents.get_first(); e; e = next(e))
            if (e->type == EV_NOTE_END || e->type == EV_PERC || e->type == EV_AUDIO_END)
                endBeat = std::max(endBeat, e->beat);
        float startBeat = calc_beat(playhead_time);
        if (endBeat <= startBeat) {
            engine.pd.status = "Nothing to export after the playhead";
            return;
        }
        bool ok = engine.exportWav(g_settings.wavName.c_str(), &gBeatOctCanvas.beatEvents, startBeat, endBeat);
        engine.pd.status = ok ? "Exported " + g_settings.wavName : "Couldn't write " + g_settings.wavName;
    }

    // ---- Recording into armed audio tracks ----
    bool recording = false;        // capturing (playback running)
    bool finishingTake = false;    // stopped; waiting for the audio thread to let go
    std::vector<float> take;       // the input captured so far
    std::vector<int> takeTracks;   // armed audio tracks when playback started

    // The Rec button in the menu bar. Audio is only recorded into armed
    // tracks, and automation only written, while it's on.
    bool recordArmed = false;

    void toggleRecord() {
        recordArmed = !recordArmed;
        if (!recordArmed) stopRecording();   // automation takes end in pollAutomation()
    }

    // ---- Latency settings (File menu), kept in ~/.config/sonnote/audio.conf ----
    // The buffer size is JACK's period; the record offset is added to the
    // round trip JACK reports, for converter delay it doesn't know about
    // (negative if recordings come out early).
    std::string bufferText;          // frames, as typed
    std::string recOffsetText = "0"; // ms, as typed
    float       recOffsetMs = 0.0f;
    uint32_t    bufferFrames = 0;    // requested; 0 = whatever JACK started with
    size_t      takeLatency = 0;     // samples to shift the current take earlier by

    static std::string audioConfPath() {
        const char* xdg = std::getenv("XDG_CONFIG_HOME");
        const char* home = std::getenv("HOME");
        std::string dir = xdg && *xdg ? std::string(xdg) : home ? std::string(home) + "/.config" : ".";
        return dir + "/sonnote/audio.conf";
    }

    // Reads the saved settings and applies the buffer size. Call once JACK runs.
    void loadAudioSettings() {
        std::ifstream f(audioConfPath());
        std::string line;
        uint32_t frames = 0;
        while (std::getline(f, line)) {
            size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string key = line.substr(0, eq), val = line.substr(eq + 1);
            if (key == "buffer")    frames = (uint32_t)std::atoi(val.c_str());
            if (key == "offset_ms") recOffsetMs = (float)std::atof(val.c_str());
        }
        if (frames && engine.setBufferSize(frames)) bufferFrames = frames;
        bufferText = std::to_string(bufferFrames ? bufferFrames : engine.bufferSize());
        char buf[32];
        std::snprintf(buf, sizeof buf, "%g", recOffsetMs);
        recOffsetText = buf;
    }

    void saveAudioSettings() {
        std::string path = audioConfPath();
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
        std::ofstream f(path);
        if (bufferFrames) f << "buffer=" << bufferFrames << "\n";
        f << "offset_ms=" << recOffsetMs << "\n";
    }

    // The buffer size box was committed. JACK needs a power of two.
    void commitBufferSize() {
        int frames = std::atoi(bufferText.c_str());
        bool pow2 = frames >= 16 && frames <= 8192 && (frames & (frames - 1)) == 0;
        if (!pow2) {
            engine.pd.status = "Buffer size must be a power of two (16 to 8192), e.g. 128 or 256";
        } else if (!engine.setBufferSize((uint32_t)frames)) {
            engine.pd.status = "JACK refused a buffer of " + std::to_string(frames) + " frames";
        } else {
            engine.pd.status = "Buffer set to " + std::to_string(frames) + " frames";
            bufferFrames = (uint32_t)frames;
            saveAudioSettings();
        }
        bufferText = std::to_string(bufferFrames ? bufferFrames : engine.bufferSize());
    }

    void commitRecOffset() {
        recOffsetMs = (float)std::atof(recOffsetText.c_str());
        char buf[32];
        std::snprintf(buf, sizeof buf, "%g", recOffsetMs);
        recOffsetText = buf;
        saveAudioSettings();
    }

    // e.g. "128 frames = 2.7 ms, round trip 8.0 ms"
    std::string latencyInfo() const {
        double sr = engine.sampleRate > 0 ? engine.sampleRate : 48000.0;
        uint32_t buf = engine.bufferSize();
        char out[96];
        std::snprintf(out, sizeof out, "%u frames = %.1f ms, round trip %.1f ms",
                      buf, buf * 1000.0 / sr, engine.roundTripLatency() * 1000.0 / sr);
        return out;
    }

    // Called as playback starts.
    void startRecordingIfArmed() {
        takeTracks.clear();
        if (!recordArmed) return;
        for (int i = 0; i < (int)g_tracks.size(); i++)
            if (g_tracks[i].type == TrackType::Audio && g_tracks[i].armed) takeTracks.push_back(i);
        if (takeTracks.empty()) return;
        // What the player hears at the start is late by the output latency,
        // and what they play arrives late by the input latency, so the take
        // is shifted earlier by both (plus the user's offset).
        double lat = engine.roundTripLatency() + recOffsetMs * engine.sampleRate / 1000.0;
        takeLatency = lat > 0 ? (size_t)std::llround(lat) : 0;
        take.clear();
        engine.drainRecording(take);   // anything left over from before
        take.clear();
        engine.setRecording(true);
        recording = true;
        gBeatOctCanvas.recording = true;
        gBeatOctCanvas.recordStartTime = playhead_time;
    }

    std::string lastTakeFile;   // the last clip the last take made ("" if none)

    // The pass being recorded, from its first beat: its samples (valid until
    // the next pollRecording()), how many, and which pass (0 = the first).
    // Only while engine.recordingActive().
    std::tuple<const float*, size_t, int> livePass() const {
        std::vector<uint64_t> ends = engine.recordPassEnds();
        size_t from = (ends.empty() ? 0 : (size_t)ends.back()) + takeLatency;
        if (from >= take.size()) return {nullptr, 0, (int)ends.size()};
        return {take.data() + from, take.size() - from, (int)ends.size()};
    }

    // Called as playback stops.
    void stopRecording() {
        if (!recording) return;
        engine.setRecording(false);
        recording = false;
        finishingTake = true;
    }

    // Call every main-loop pass: collects the input, and once the audio
    // thread has stopped capturing, turns the take into clips. Returns true
    // when a take was finished (redraw).
    bool pollRecording() {
        if (!recording && !finishingTake) return false;
        engine.drainRecording(take);
        if (!finishingTake || engine.recordingActive()) return false;
        engine.drainRecording(take);
        finishingTake = false;
        gBeatOctCanvas.recording = false;
        finishTake();
        return true;
    }

    // Turns the finished take into clips. Each pass round the loop is a take
    // of its own; every armed track gets each take saved as
    // recordings/<track>-N.wav and laid down in order, overwriting whatever
    // it overlaps (earlier passes and earlier clips), like tape.
    void finishTake() {
        if (take.empty()) return;
        std::vector<uint64_t> ends = engine.recordPassEnds();
        ends.push_back(take.size());
        float startBeat = (float)engine.recordStartBeat();   // every pass starts here

        // A pass is worth keeping unless a later pass covers all of it.
        // Every boundary moves takeLatency later in the take: the audio for
        // a pass's first beat came in that long after the beat was played.
        struct Pass { size_t from, to; };
        std::vector<Pass> passes;
        size_t from = std::min(takeLatency, take.size());
        for (uint64_t e : ends) {
            size_t to = std::min<size_t>(e + takeLatency, take.size());
            if (to > from) passes.push_back({from, to});
            from = to;
        }
        std::vector<Pass> kept;
        for (size_t k = 0; k < passes.size(); k++) {
            size_t len = passes[k].to - passes[k].from;
            bool covered = false;
            for (size_t j = k + 1; j < passes.size(); j++)
                if (passes[j].to - passes[j].from >= len) covered = true;
            if (!covered) kept.push_back(passes[k]);
        }

        std::string saved;
        for (int t : takeTracks) {
            if (t >= (int)g_tracks.size() || g_tracks[t].type != TrackType::Audio) continue;
            for (const Pass& p : kept) {
                Clip clip;
                clip.samples.assign(take.begin() + p.from, take.begin() + p.to);
                clip.file = nextTakeFile(g_tracks[t].name);
                writeMonoWav(clip.file, clip.samples);
                recordings.insert(clip.file);
                clip.computePeaks();
                float endBeat = gBeatOctCanvas.beatAfterSamples(startBeat, (double)clip.samples.size());
                saved = clip.file;
                layDownClip(t, std::move(clip), startBeat, endBeat);
            }
        }
        lastTakeFile = saved;
        if (!saved.empty())
            engine.pd.status = "Recorded " + saved + " (" + std::to_string(take.size() / (int)engine.sampleRate) + " s)";
        take.clear();
    }

    // recordings/<track name>-N.wav for the lowest N not on disk yet
    static std::string nextTakeFile(const std::string& trackName) {
        std::string base;
        for (char ch : trackName)
            base += (std::isalnum((unsigned char)ch) || ch == '-' || ch == '_') ? ch : '_';
        if (base.empty()) base = "track";
        std::error_code ec;
        std::filesystem::create_directories("recordings", ec);
        for (int n = 1;; n++) {
            std::string file = "recordings/" + base + "-" + std::to_string(n) + ".wav";
            if (!std::filesystem::exists(file)) return file;
        }
    }

    void writeMonoWav(const std::string& file, const std::vector<float>& samples) {
        SF_INFO info{};
        info.samplerate = (int)engine.sampleRate;
        info.channels = 1;
        info.format = SF_FORMAT_WAV | SF_FORMAT_FLOAT;
        if (SNDFILE* snd = sf_open(file.c_str(), SFM_WRITE, &info)) {
            sf_writef_float(snd, samples.data(), (sf_count_t)samples.size());
            sf_close(snd);
        } else {
            std::fprintf(stderr, "Couldn't write %s\n", file.c_str());
        }
    }

    // Adds a clip on track t over [startBeat, endBeat], cutting away whatever
    // part of the track's other clips it covers: clips inside it are removed,
    // ones overlapping an edge are trimmed, and one spanning it is split.
    void layDownClip(int t, Clip clip, float startBeat, float endBeat) {
        Canvas2D& c = gBeatOctCanvas;
        c.pushUndo();
        const float eps = 1e-6f;

        for (const Canvas2D::ClipSpan& sp : c.clipSpans()) {
            if (sp.start->profile != t) continue;
            float s0 = sp.start->beat, e0 = sp.end->beat;
            if (e0 <= startBeat + eps || s0 >= endBeat - eps) continue;   // no overlap

            bool keepsHead = s0 < startBeat - eps;   // part before the new clip survives
            bool keepsTail = e0 > endBeat + eps;     // part after it survives
            Clip* old = Canvas2D::clipOf(sp.start);

            if (keepsTail) {
                // The tail plays from further into the old audio
                uint64_t tailStart = old ? old->startSample + (uint64_t)std::llround(c.samplesBetween(s0, endBeat)) : 0;
                if (keepsHead) {
                    // Split: the tail becomes a clip of its own
                    Clip tail = old ? *old : Clip{};
                    tail.startSample = tailStart;
                    uint32_t index = addClip(t, std::move(tail));
                    addClipEvent(t, index, endBeat, EV_AUDIO_START);
                    addClipEvent(t, index, e0, EV_AUDIO_END);
                } else {
                    if (old) old->startSample = tailStart;
                    c.moveEvent(sp.start, endBeat);
                }
            }
            if (keepsHead) {
                c.moveEvent(sp.end, startBeat);
            } else if (!keepsTail) {
                c.beatEvents.remove_event(sp.start);   // entirely covered
                c.beatEvents.remove_event(sp.end);
            }
        }

        uint32_t index = addClip(t, std::move(clip));
        addClipEvent(t, index, startBeat, EV_AUDIO_START);
        addClipEvent(t, index, endBeat, EV_AUDIO_END);
    }

    uint32_t addClip(int t, Clip clip) {
        std::lock_guard<std::mutex> lock(g_clipsMutex);
        g_clips[t].push_back(std::move(clip));
        return (uint32_t)g_clips[t].size() - 1;
    }

    void addClipEvent(int t, uint32_t index, float beat, int type) {
        Canvas2D& c = gBeatOctCanvas;
        Event* ev = new Event(beat, type);
        ev->id = index;
        ev->profile = t;
        ev->time = calc_time(beat);
        c.beatEvents.insert(ev);
    }

    // ---- Recording automation ----
    // While playing with Rec on, moving a control in a plugin's window
    // writes it into that parameter's lane at the playhead, replacing what
    // was there, for as long as the control keeps moving (touch). Playback
    // leaves the lane alone meanwhile, so it doesn't fight the control.
    struct AutoTake {
        int track, plugin;
        uint32_t param;
        float from, last;   // beats written so far in this pass
        std::chrono::steady_clock::time_point lastEdit;
    };
    std::vector<AutoTake> autoTakes;
    float lastPlayBeat = 0.0f;
    static constexpr std::chrono::milliseconds TOUCH_RELEASE{400};

    void endAutoTake(const AutoTake& tk) {
        std::lock_guard<std::mutex> lock(g_automationMutex);
        if (AutoLane* lane = findAutoLane(tk.track, tk.plugin, tk.param)) {
            lane->held = false;
            simplifyAutoPoints(lane->points, tk.from, tk.last, 0.003f);
        }
    }

    void endAutoTakes() {
        for (const AutoTake& tk : autoTakes) endAutoTake(tk);
        autoTakes.clear();
    }

    void recordAutoPoint(int t, int k, vst3::Plugin& p, const vst3::ParamEdit& e, float beat) {
        std::string name;
        if (!findAutoLane(t, k, e.id)) name = p.name() + ": " + p.paramName(e.id);
        recordLanePoint(t, k, e.id, name, (float)e.value, beat);
    }

    // Writes value into lane (t, plugin, param) at beat as part of a take
    void recordLanePoint(int t, int plugin, uint32_t param, const std::string& name, float value, float beat) {
        auto now = std::chrono::steady_clock::now();
        AutoLane* lane = ensureAutoLane(t, plugin, param, name);
        if (!lane) return;
        auto tk = std::find_if(autoTakes.begin(), autoTakes.end(), [&](const AutoTake& a) {
            return a.track == t && a.plugin == plugin && a.param == param;
        });
        std::lock_guard<std::mutex> lock(g_automationMutex);
        if (tk == autoTakes.end()) {
            lane->held = true;
            autoTakes.push_back({t, plugin, param, beat, beat, now});
        } else {
            eraseAutoPoints(lane->points, tk->last, beat);   // what was there gets replaced
            tk->last = beat;
            tk->lastEdit = now;
        }
        putAutoPoint(lane->points, beat, value);
    }

    // The track's fader was moved: it's the gain from now on, and while
    // playing with Rec on the move is written into the gain lane
    void faderMoved(int t) {
        if (t < 0 || t >= (int)g_tracks.size()) return;
        Track& tr = g_tracks[t];
        tr.gainDb = tr.faderDb;
        applyTrackGains();
        if (playing && recordArmed)
            recordLanePoint(t, AUTO_TRACK_GAIN, 0, "Gain", valueFromTrackDb(tr.gainDb), (float)engine.playheadBeat());
    }

    // Every pass: each fader shows the track's gain lane at the playhead
    // while it has points (and isn't being recorded), otherwise the fader's
    // own value. A fader being dragged is left alone.
    void syncFaders() {
        float beat = (float)engine.playheadBeat();
        std::lock_guard<std::mutex> lock(g_automationMutex);
        for (int t = 0; t < (int)g_tracks.size(); t++) {
            Track& tr = g_tracks[t];
            if (ui.dragging && ui.dragging->target == &tr.faderDb) continue;
            AutoLane* lane = trackGainLane(t);
            tr.faderDb = lane ? trackDbFromValue(lane->valueAt(beat)) : tr.gainDb;
        }
    }

    // The track's gain lane if it's in charge of the gain (has points and
    // isn't being recorded), else nullptr
    static AutoLane* trackGainLane(int t) {
        AutoLane* lane = findAutoLane(t, AUTO_TRACK_GAIN, 0);
        return lane && !lane->points.empty() && !lane->held ? lane : nullptr;
    }

    // Call every main-loop pass: collects the edits made in plugin windows
    // (recording them when it should) and ends takes whose control has
    // stopped moving. Returns true if any lane changed (redraw).
    bool pollAutomation() {
        const bool rec = playing && recordArmed;
        const float beat = (float)engine.playheadBeat();
        bool changed = false;
        if (beat + 1e-4f < lastPlayBeat) endAutoTakes();   // looped (or restarted): a new pass
        lastPlayBeat = beat;

        std::vector<vst3::ParamEdit> edits;
        for (int t = 0; t < (int)g_tracks.size(); t++) {
            int count = 1 + (int)engine.effects(t).size();
            for (int k = 0; k < count; k++) {
                vst3::Plugin* p = engine.plugin(t, k);
                if (!p) continue;
                edits.clear();
                p->takeEdits(edits);
                changed |= !edits.empty();   // the chain bar's sliders show them too
                if (!rec) continue;
                for (const vst3::ParamEdit& e : edits) recordAutoPoint(t, k, *p, e, beat);
            }
        }

        auto now = std::chrono::steady_clock::now();
        for (size_t i = 0; i < autoTakes.size();) {
            if (rec && now - autoTakes[i].lastEdit < TOUCH_RELEASE) { i++; continue; }
            endAutoTake(autoTakes[i]);
            autoTakes.erase(autoTakes.begin() + i);
            changed = true;
        }
        return changed;
    }

    void toggleAutomationMode() {
        Canvas2D& c = gBeatOctCanvas;
        if (c.autoEdit.mode != Canvas2D::AUTO_DRAG_NONE) c.applyTempo();   // a stroke cut short
        c.autoMode = !c.autoMode;
        c.globalLane = -1;
        c.picker = {};
        c.autoEdit = {};
        c.cancelEdit();
    }

    // The Tempo and Master gain buttons: shows that lane, or back to the
    // track's lane if it's already showing
    void toggleGlobalLane(int lane) {
        Canvas2D& c = gBeatOctCanvas;
        c.globalLane = c.autoMode && c.globalLane == lane ? -1 : lane;
        c.autoMode = true;
        c.picker = {};
        c.autoEdit = {};
        c.cancelEdit();
    }

    // The button on a track's row in automation mode
    void openAutomationPicker(int i) {
        selectTrack(i);
        gBeatOctCanvas.autoMode = true;
        gBeatOctCanvas.globalLane = -1;
        gBeatOctCanvas.openPicker(i);
    }

    // ---- Save / load prompt ----

    struct FilePrompt {
        bool open = false;
        bool saving = false;      // otherwise loading
        bool quitAfter = false;   // opened from the quit prompt
        std::string path;         // as typed
        std::string message;      // error, or Tab's list of matches
        std::string confirmed;    // the file the user agreed to overwrite
    } filePrompt;

    std::string projectFile = "session.son";   // last saved / loaded

    void openFilePrompt(bool saving, bool quitAfter = false) {
        filePrompt = {};
        filePrompt.open = true;
        filePrompt.saving = saving;
        filePrompt.quitAfter = quitAfter;
        filePrompt.path = projectFile;
        SDL_StartTextInput();   // the text arrives as SDL_TEXTINPUT
    }

    static std::string expandHome(const std::string& path) {
        const char* home = std::getenv("HOME");
        if (home && (path == "~" || path.rfind("~/", 0) == 0)) return home + path.substr(1);
        return path;
    }

    // Tab: extends the typed path as far as the folders and .son files allow.
    void completeFilePrompt() {
        namespace fs = std::filesystem;
        FilePrompt& fp = filePrompt;
        fp.message.clear();
        fs::path typed(expandHome(fp.path));
        fs::path dir = typed.parent_path();
        std::string prefix = typed.filename().string();

        std::vector<std::string> matches;
        std::error_code ec;
        fs::directory_iterator it(dir.empty() ? fs::path(".") : dir, ec), end;
        for (; !ec && it != end; it.increment(ec)) {
            std::string name = it->path().filename().string();
            if (name.rfind(prefix, 0) != 0) continue;
            if (name[0] == '.' && (prefix.empty() || prefix[0] != '.')) continue;
            std::error_code dirEc;
            bool isDir = it->is_directory(dirEc);
            if (isDir) matches.push_back(name + "/");
            else if (it->path().extension() == ".son") matches.push_back(name);
        }
        if (matches.empty()) { fp.message = "No matches"; return; }
        std::sort(matches.begin(), matches.end());

        std::string common = matches[0];
        for (const std::string& m : matches) {
            size_t n = 0;
            while (n < common.size() && n < m.size() && common[n] == m[n]) n++;
            common.resize(n);
        }
        fp.path += common.substr(prefix.size());
        if (matches.size() > 1)
            for (const std::string& m : matches) fp.message += m + "  ";
    }

    // Enter: returns true once the file has been saved / loaded. Otherwise
    // filePrompt.message says why not and the prompt stays up.
    bool submitFilePrompt() {
        namespace fs = std::filesystem;
        FilePrompt& fp = filePrompt;
        fp.message.clear();
        if (fp.path.empty()) { fp.message = "Type a file name"; return false; }
        std::string path = expandHome(fp.path);
        if (fp.saving) {
            if (fs::path(path).filename().empty()) { fp.message = "Type a file name"; return false; }
            if (!fs::path(path).has_extension()) path += ".son";
            std::error_code ec;
            if (fs::is_directory(path, ec)) { fp.message = "That is a folder"; return false; }
            if (path != projectFile && path != fp.confirmed && fs::exists(path, ec)) {
                fp.confirmed = path;
                fp.message = "Already exists. Enter again to overwrite it";
                return false;
            }
            if (!saveProject(path)) { fp.message = "Couldn't write " + path; return false; }
        } else if (!loadProject(path)) {
            fp.message = "Missing, or not a Sonnote project: " + path;
            return false;
        }
        projectFile = path;
        engine.pd.status = (fp.saving ? "Saved " : "Loaded ") + path;
        fp.open = false;
        return true;
    }

    bool saveProject(const std::string& path) {
        collectPluginStates();
        // A clip whose take was deleted as unused but has come back (undo
        // after a track move, say) still has its audio: write it out again
        for (Event* e = gBeatOctCanvas.beatEvents.get_first(); e; e = next(e)) {
            const Clip* c = e->type == EV_AUDIO_START ? Canvas2D::clipOf(e) : nullptr;
            std::error_code ec;
            if (c && !c->samples.empty() && isRecordingFile(c->file) && !std::filesystem::exists(c->file, ec)) {
                writeMonoWav(c->file, c->samples);
                recordings.insert(c->file);
            }
        }
        bool ok = save_song(path, gBeatOctCanvas.beatEvents, g_tracks, g_clips, g_automation,
                            gBeatOctCanvas.viewState(), scene);
        if (ok) {
            recordingsSaved();
            pruneRecordings();   // ones only the old file still used
        }
        for (Track& t : g_tracks) {   // only needed in the file
            t.instrumentState.clear();
            t.effectStates.clear();
        }
        return ok;
    }

    // Returns false, with the current project untouched, unless `path` is a
    // project file: everything below throws the current one away.
    bool loadProject(const std::string& path) {
        {
            std::ifstream f(path, std::ios::binary);
            char magic[4] = {};
            if (!f.read(magic, 4) || std::strncmp(magic, "SONN", 4) != 0) return false;
        }
        std::vector<std::vector<Clip>> clips(MAX_TRACKS);
        std::vector<std::vector<AutoLane>> automation(MAX_TRACKS);
        std::array<std::vector<AutoPoint>, GLOBAL_LANES> globalLanes;
        gBeatOctCanvas.clipEdit = {};
        gBeatOctCanvas.picker = {};
        gBeatOctCanvas.autoEdit = {};
        // The project being left: its history goes, so whatever only that
        // used is unused now
        pruneRecordings(false);
        gBeatOctCanvas.forgetNotes();
        gBeatOctCanvas.clearHistory();
        autoTakes.clear();   // their lanes are about to go
        scene = anim::Scene();   // files from before animation have none
        animSelect(-1);
        load_song(path, &gBeatOctCanvas, g_tracks, &gBeatOctCanvas.nextID, clips, engine.sampleRate,
                  automation, globalLanes, g_baseBpm, scene);
        engine.setFrequency(ref);   // the file may have its own reference frequency
        {
            std::lock_guard<std::mutex> lock(g_clipsMutex);
            g_clips = std::move(clips);
        }
        {
            std::lock_guard<std::mutex> lock(g_automationMutex);
            g_automation = std::move(automation);
            g_automation.resize(MAX_TRACKS);
            for (int k = 0; k < GLOBAL_LANES; k++) g_globalLanes[k].points = std::move(globalLanes[k]);
        }
        gBeatOctCanvas.applyTempo();
        g_tracks.reserve(MAX_TRACKS);
        // Perc tracks start with a patch, unless they play a VST3 instrument
        for (Track& t : g_tracks)
            if (t.type == TrackType::Perc && t.pdPatch.empty() && t.vstInstrument.empty())
                t.pdPatch = freePercPatchName(g_tracks);
        syncEngine();
        tracksChanged = true;
        trackScroll = 0.0f;
        selectTrack(std::min(g_currentTrack, (int)g_tracks.size() - 1));   // refresh the panel
        recordings.clear();   // the old project's are its own business now
        recordingsSaved();
        return true;
    }
};

// One oscillator column. The three columns differ only in x and index.
static void addOscColumn(ui::Widget& cw, App& app, int k, float x) {
    using namespace ui;
    OSCSettings& s = app.profile.settings[k];
    auto send     = [&app](Widget&) { app.sendProfile(); };
    auto percOnly = [] { return currentTrackType() == TrackType::Perc; };
    std::string name = "OSC" + std::to_string(k + 1);

    cw.add(button({x, 10, 120, 15}, "", [&app, k](Widget&) {
        auto& wt = app.profile.settings[k].waveType;
        wt = nextWave(wt);
        app.sendProfile();
    }))->labelFn = [&app, k, name] {
        return name + ": " + waveName(app.profile.settings[k].waveType);
    };

    cw.add(slider({x,  30, 120, 15}, "Attack",  &s.attack,  0, 3, 1, send));
    cw.add(slider({x,  50, 120, 15}, "Decay",   &s.decay,   0, 3, 1, send));
    cw.add(slider({x,  70, 120, 15}, "Sustain", &s.sustain, 0, 1, 1, send));
    cw.add(slider({x,  90, 120, 15}, "Release", &s.release, 0, 3, 1, send));
    cw.add(slider({x, 110, 120, 15}, "Gain",    &s.gain,    0, 1, 5, send));
    cw.add(slider({x, 130, 120, 15}, "Hold",    &s.hold,    0, 1, 3, send))
        ->visibleFn = percOnly;

    cw.add(textBox({x + 50, 150, 70, 15}, "Freq:", &app.freqText[k], [&app, k](Widget&) {
        if (app.freqText[k].empty()) return;
        app.profile.settings[k].freq = (float)std::atof(app.freqText[k].c_str());
        app.sendProfile();
    }, /*labelLeft=*/true, {0.8f, 0.7f, 0.3f}))->visibleFn = percOnly;
}

static std::string gainLabel(float db) {
    if (db <= PdHost::MIN_DB) return "Gain: -inf dB";
    char buf[32];
    std::snprintf(buf, sizeof buf, "Gain: %+.1f dB", db);
    return buf;
}

// Small toggle button on a track row (mute / solo / record).
static void addTrackToggle(ui::Widget& row, App& app, float x, const char* label,
                           bool Track::*flag, ui::Color on, int i) {
    using namespace ui;
    Widget* w = row.add(button({x, 3, 19, 16}, label, [&app, flag, i](Widget&) {
        g_tracks[i].*flag = !(g_tracks[i].*flag);
        app.applyTrackGains();
    }));
    w->textColor = {1, 1, 1};
    w->colorFn = [flag, on, i] {
        return g_tracks[i].*flag ? on : Color{0.30f, 0.30f, 0.33f};
    };
}

// (Re)creates one row per track. Called before drawing whenever the track
// list changed, never from inside a widget callback (it frees the widgets).
static void rebuildTrackRows(App& app) {
    using namespace ui;
    Widget* list = app.trackList;
    app.ui.dragging = nullptr;   // a gain slider may be about to go
    if (app.renaming >= 0) {   // the box being typed into is about to go
        app.ui.focused = nullptr;
        app.renaming = -1;
    }
    list->children.clear();
    app.nameBoxes.clear();
    app.tracksChanged = false;

    const float rowW = TRACK_PANEL_W - 8.0f;
    for (int i = 0; i < (int)g_tracks.size(); i++) {
        auto select = [&app, i](Widget&) { app.selectTrack(i); };

        // The row itself is a button, so clicking anywhere on it selects the track
        Widget* row = list->add(button({}, "", select));
        row->layoutFn = [&app, i](const Rect& p) {
            return Rect{p.x + 4, p.y + i * TRACK_ROW_H - app.trackScroll + 2,
                        p.w - 8, TRACK_ROW_H - 4};
        };
        row->visibleFn = [&app, list, i] {
            float top = i * TRACK_ROW_H - app.trackScroll;
            return top >= -0.5f && top + TRACK_ROW_H <= list->screen.h + 0.5f;
        };
        row->colorFn = [i] {
            return i == g_currentTrack ? Color{0.25f, 0.25f, 0.30f} : Color{0.14f, 0.14f, 0.16f};
        };

        // Colour strip down the left edge
        row->add(button({0, 0, 6, TRACK_ROW_H - 4}, "", select))
            ->colorFn = [i] { return g_tracks[i].color; };

        // "<hotkey>  <name>". Double-click to rename.
        Widget* name = row->add(button({10, 3, rowW - 100, 16}, "", select));
        name->fill = false;
        name->textColor = {1, 1, 1};
        name->labelFn = [&app, i] {
            if (app.deleteArmed == i) return std::string("Delete? Click x again");
            std::string key = i < 9 ? std::to_string(i + 1) : i == 9 ? "0" : " ";
            return key + "  " + g_tracks[i].name;
        };
        name->visibleFn = [&app, i] { return app.renaming != i; };
        name->onDoubleClick = [&app, i](Widget&) { app.startRename(i); };
        row->onDoubleClick = name->onDoubleClick;

        Widget* box = row->add(textBox({10, 3, rowW - 100, 16}, "", &app.nameText));
        box->maxLen = 16;
        box->textColor = {1, 1, 1};
        box->colorFn = [] { return Color{0.14f, 0.14f, 0.16f}; };
        box->visibleFn = [&app, i] { return app.renaming == i; };
        box->onCommit = [&app](Widget&) { app.finishRename(); };
        app.nameBoxes.push_back(box);

        addTrackToggle(*row, app, rowW - 88, "M", &Track::mute, {0.85f, 0.55f, 0.15f}, i);
        addTrackToggle(*row, app, rowW - 66, "S", &Track::solo, {0.25f, 0.55f, 0.85f}, i);
        if (g_tracks[i].type == TrackType::Audio)
            addTrackToggle(*row, app, rowW - 44, "R", &Track::armed, {0.85f, 0.15f, 0.15f}, i);

        // Delete: the first click arms it, a second click deletes
        Widget* del = row->add(button({rowW - 22, 3, 19, 16}, "x", [&app, i](Widget&) {
            if (app.deleteArmedBefore == i) app.deleteTrack(i);
            else app.deleteArmed = i;
        }));
        del->textColor = {1, 1, 1};
        del->colorFn = [&app, i] {
            return app.deleteArmed == i ? Color{0.85f, 0.15f, 0.15f} : Color{0.30f, 0.30f, 0.33f};
        };

        Widget* gain = row->add(slider({10, 23, rowW - 16, 15}, "Gain", &g_tracks[i].faderDb,
                                       PdHost::MIN_DB, 12.0f, 1.0f,
                                       [&app, i](Widget&) { app.faderMoved(i); }));
        gain->labelFn = [i] {
            std::string label = gainLabel(g_tracks[i].faderDb);
            if (App::trackGainLane(i)) label.insert(4, " (auto)");   // "Gain (auto): ..."
            return label;
        };

        // In automation mode the current track's gain slider becomes the
        // button that picks which lane to show
        auto autoShown = [i] { return gBeatOctCanvas.autoMode && i == g_currentTrack; };
        gain->visibleFn = [autoShown] { return !autoShown(); };
        Widget* pick = row->add(button({10, 23, rowW - 16, 15}, "",
                                       [&app, i](Widget&) { app.openAutomationPicker(i); },
                                       {0.22f, 0.36f, 0.50f}));
        pick->textColor = {1, 1, 1};
        pick->visibleFn = autoShown;
        pick->labelFn = [i] {
            std::string label = "Auto: " + autoTargetName(g_tracks[i]);
            if (label.size() > 26) label = label.substr(0, 24) + "..";
            return label;
        };
    }
}

// "name: value", cut to fit in `chars`, losing the name's end before the value's
static std::string chainLabel(const std::string& name, const std::string& value, size_t chars) {
    if (value.empty()) return name.size() > chars ? name.substr(0, chars - 2) + ".." : name;
    size_t room = chars > value.size() + 2 ? chars - value.size() - 2 : 4;
    return ((name.size() > room ? name.substr(0, room - 1) + "." : name) + ": " + value).substr(0, chars);
}

static void buildChainCard(App& app, ChainCard& card, int index) {
    using namespace ui;
    ChainCard* c = &card;
    const Color head{0.30f, 0.30f, 0.33f};

    card.widget = app.chainList->add(panelFn([&app, index](const Rect& p) {
        return Rect{p.x + (index - app.chainFirst) * (CHAIN_CARD_W + CHAIN_CARD_GAP), p.y, CHAIN_CARD_W, p.h};
    }, {0.14f, 0.14f, 0.16f}));
    Widget* w = card.widget;
    w->visibleFn = [&app, index] {
        return index >= app.chainFirst && index < app.chainFirst + app.chainFits();
    };

    if (index > 0) {   // the signal goes this way
        Widget* arrow = w->add(button({-12, 70, 10, 16}, ">", {}));
        arrow->fill = false;
        arrow->textColor = {0.7f, 0.7f, 0.7f};
    }

    // Top line: the name, then the card's buttons
    Widget* name = w->add(button({2, 2, 122, 16}, "", {}));
    name->fill = false;
    name->textColor = {1, 1, 1};
    if (card.slot == CHAIN_ADD) {
        name->label = "+ Add effect";
    } else {
        name->labelFn = [&app, c] {
            if (app.chainArmed == c->uid) return std::string("Click x again");
            std::string prefix = c->slot == AUTO_INSTRUMENT ? "Inst " : std::to_string(c->slot) + " ";
            return chainLabel(prefix + c->plugin->name(), "", 16);
        };
        auto small = [&](Rect r, const char* label, std::function<void(Widget&)> fn) {
            Widget* b = w->add(button(r, label, std::move(fn), head));
            b->textColor = {1, 1, 1};
            return b;
        };
        small({166, 2, 46, 16}, "", [&app, c](Widget&) {
            if (!app.cardLive(*c)) return;
            if (c->plugin->editorOpen()) c->plugin->closeEditor();
            else if (!c->plugin->openEditor()) app.engine.pd.status = c->plugin->name() + " has no editor window";
        })->labelFn = [c] { return std::string(c->plugin->editorOpen() ? "Close" : "UI"); };

        if (card.slot >= 1) {
            small({126, 2, 18, 16}, "<", [&app, c](Widget&) {
                if (app.cardLive(*c)) app.swapWithNext(c->slot - 1);
            })->visibleFn = [c] { return c->slot > 1; };
            small({146, 2, 18, 16}, ">", [&app, c](Widget&) {
                if (app.cardLive(*c)) app.swapWithNext(c->slot);
            })->visibleFn = [&app, c] { return c->slot < (int)app.engine.effects(g_currentTrack).size(); };

            // Like a track's delete button: the first click arms it, a second removes
            Widget* del = small({214, 2, 19, 16}, "x", [&app, c](Widget&) {
                if (!app.cardLive(*c)) return;
                if (app.chainArmedBefore == c->uid) app.removeEffect(c->slot);
                else app.chainArmed = c->uid;
            });
            del->colorFn = [&app, c, head] {
                return app.chainArmed == c->uid ? Color{0.85f, 0.15f, 0.15f} : head;
            };
        }
    }

    // Second line: the filter, and how many rows it leaves
    Widget* find = w->add(textBox({54, 22, 104, 16}, "Find:", &card.filter,
                                  [c](Widget&) { c->scroll = 0; c->applyFilter(); }, /*labelLeft=*/true));
    find->textColor = {1, 1, 1};
    find->maxLen = card.slot == CHAIN_ADD ? 255 : 31;
    if (card.slot == CHAIN_ADD) {
        // Enter adds the first match, or tries the text as a name or path
        find->onEnter = [&app, c](Widget&) {
            if (c->filter.empty()) return;
            const vst3::ParamInfo* first = c->row(0);
            app.addEffect(first ? first->name : c->filter);
            c->filter.clear();
            c->applyFilter();
        };
    }
    Widget* count = w->add(button({162, 22, 72, 16}, "", {}));
    count->fill = false;
    count->textColor = {0.7f, 0.7f, 0.7f};
    count->labelFn = [c] {
        int n = (int)c->matches.size();
        if (n <= CHAIN_ROWS) return std::to_string(n);
        return std::to_string(c->scroll + 1) + "-" + std::to_string(std::min(n, c->scroll + CHAIN_ROWS)) +
               "/" + std::to_string(n);
    };

    // The rows
    for (int r = 0; r < CHAIN_ROWS; r++) {
        Rect rect{4, CHAIN_HEAD_H + r * CHAIN_ROW_H, CHAIN_CARD_W - 8, CHAIN_ROW_H - 2};
        Widget* row;
        if (card.slot == CHAIN_ADD) {
            row = w->add(button(rect, "", [&app, c, r](Widget&) {
                if (const vst3::ParamInfo* e = c->row(r)) app.addEffect(e->name);
            }, {0.20f, 0.20f, 0.22f}));
            row->textColor = {1, 1, 1};
            row->labelFn = [c, r] {
                const vst3::ParamInfo* e = c->row(r);
                return e ? chainLabel(e->name, "", 30) : std::string();
            };
        } else {
            row = w->add(slider(rect, "", &card.values[r], 0.0f, 1.0f, 1.0f, [&app, c, r](Widget&) {
                const vst3::ParamInfo* e = c->row(r);
                if (e && app.cardLive(*c)) c->plugin->editParam(e->id, c->values[r]);
            }));
            row->labelFn = [c, r] {
                const vst3::ParamInfo* e = c->row(r);
                return e ? chainLabel(e->name, c->plugin->paramText(e->id, c->values[r]), 30) : std::string();
            };
        }
        row->visibleFn = [c, r, w] {
            return c->row(r) && CHAIN_HEAD_H + (r + 1) * CHAIN_ROW_H <= w->screen.h + 2;
        };
    }

    Widget* none = w->add(button({6, CHAIN_HEAD_H, CHAIN_CARD_W - 12, 16}, "", {}));
    none->fill = false;
    none->textColor = {0.7f, 0.7f, 0.7f};
    none->labelFn = [c] {
        if (c->slot != CHAIN_ADD) return std::string(c->entries.empty() ? "No parameters" : "No match");
        return std::string(c->filter.empty() ? "No VST3 effects found" : "Enter: load as name or path");
    };
    none->visibleFn = [c] { return c->matches.empty(); };
}

// Brings the cards up to date with the current track's plugins, keeping the
// scroll position and filter of the ones that stay.
static void rebuildChain(App& app) {
    struct Want {
        int slot;
        vst3::Plugin* plugin;
        uint64_t uid() const { return plugin ? plugin->uid() : 0; }
    };
    std::vector<Want> want;
    if (vst3::Plugin* p = app.engine.instrument(g_currentTrack)) want.push_back({AUTO_INSTRUMENT, p});
    int k = 1;
    for (vst3::Plugin* p : app.engine.effects(g_currentTrack)) want.push_back({k++, p});
    want.push_back({CHAIN_ADD, nullptr});

    const auto& have = app.chainCards;
    if (want.size() == have.size() &&
        std::equal(want.begin(), want.end(), have.begin(), [](const Want& a, const auto& b) {
            return a.slot == b->slot && a.uid() == b->uid;
        })) return;

    // The widgets are about to go, along with anything pointing at them
    auto inChain = [&app](ui::Widget* w) {
        for (; w; w = w->parent) if (w == app.chainList) return true;
        return false;
    };
    if (inChain(app.ui.focused)) app.ui.focused = nullptr;
    if (inChain(app.ui.dragging)) app.ui.dragging = nullptr;
    app.chainList->children.clear();

    std::vector<std::unique_ptr<ChainCard>> old = std::move(app.chainCards);
    app.chainCards.clear();
    for (const Want& w : want) {
        auto same = std::find_if(old.begin(), old.end(), [&](const auto& c) {
            return c && c->uid == w.uid();
        });
        std::unique_ptr<ChainCard> card;
        if (same != old.end()) {
            card = std::move(*same);
        } else {
            card = std::make_unique<ChainCard>();
            if (w.plugin) card->entries = w.plugin->parameters();
            else for (const vst3::PluginInfo& info : vst3::plugins()) {
                // The same folder can be scanned twice, e.g. /usr/lib64 -> /usr/lib
                auto& e = card->entries;
                bool listed = std::any_of(e.begin(), e.end(), [&](const auto& x) { return x.name == info.name; });
                if (!info.instrument && !listed) e.push_back({0, info.name});
            }
            card->applyFilter();
        }
        card->slot = w.slot;
        card->plugin = w.plugin;
        card->uid = w.uid();
        buildChainCard(app, *card, (int)app.chainCards.size());
        app.chainCards.push_back(std::move(card));
    }
}

// Sliders show the plugins' current values, however they got there
static void refreshChain(App& app) {
    for (auto& c : app.chainCards) {
        if (!c->plugin) continue;
        for (int r = 0; r < CHAIN_ROWS; r++)
            if (const vst3::ParamInfo* e = c->row(r)) c->values[r] = (float)c->plugin->paramValue(e->id);
    }
}

// The animation editor's panel, right of the stage. Layout coordinates are
// relative to the panel's top-left; text boxes have their label above them.
template <class Below>
static void buildAnimInspector(App& app, ui::Widget* content, Below below) {
    using namespace ui;
    Widget* insp = content->add(panelFn([below](const Rect& p) {
        Rect r = below(p);
        return Rect{r.x + r.w - ANIM_PANEL_W, r.y, ANIM_PANEL_W, r.h};
    }, {0.08f, 0.08f, 0.09f}));
    insp->visibleFn = [&app] { return app.animView; };

    auto label = [&](Rect r, std::function<std::string()> fn, Color c = {0.8f, 0.8f, 0.8f}) {
        Widget* w = insp->add(button(r, "", {}));
        w->fill = false;
        w->textColor = c;
        w->labelFn = std::move(fn);
        return w;
    };
    auto btn = [&](Rect r, const char* text, std::function<void(Widget&)> fn) {
        Widget* w = insp->add(button(r, text, std::move(fn), {0.20f, 0.20f, 0.22f}));
        w->textColor = {1, 1, 1};
        return w;
    };

    label({8, 4, 290, 16}, [] { return std::string("Add at the playhead:"); });
    const char* kinds[] = {"Tri", "Square", "Hex", "Circle", "Points"};
    for (int k = 0; k < 5; k++)
        btn({8.0f + k * 59, 24, 55, 18}, kinds[k], [&app, k](Widget&) { app.animAddShape(k); });
    btn({8, 46, 144, 18}, "Add demo shapes", [&app](Widget&) { app.animAddDemo(); });
    Widget* del = btn({156, 46, 144, 18}, "Delete shape", [&app](Widget&) { app.animDeleteSelected(); });
    del->visibleFn = [&app] { return app.animSelected() != nullptr; };

    label({8, 74, 290, 16}, [&app] {
        const anim::Shape* s = app.animSelected();
        if (!s) return std::string(app.scene.shapes.empty() ? "" : "Click a shape to edit it");
        const double beat = calc_beat(playhead_time);
        return std::string("Selected") + (anim::isVisible(*s, beat) ? "" : " (off stage now)") + ":";
    });

    // A point shape has two tabs: the shape as a whole, and its points
    auto pointTabs = [&app] { return app.animPointShape() != nullptr; };
    for (int page = 0; page < 2; page++) {
        Widget* tab = btn({150.0f + page * 76, 74, 72, 18}, page ? "Points" : "Shape",
                          [&app, page](Widget&) { app.animEdit.page = page; });
        tab->visibleFn = pointTabs;
        tab->colorFn = [&app, page] {
            return app.animEdit.page == page ? Color{0.30f, 0.38f, 0.55f} : Color{0.20f, 0.20f, 0.22f};
        };
    }
    const size_t shapePageFrom = insp->children.size();

    const struct { int field; const char* label; } fields[] = {
        {App::AF_NAME, "Name"},
        {App::AF_TRACK, "Track"},
        {App::AF_X, "x  (stage: -1.78 to 1.78)"},
        {App::AF_Y, "y  (stage: -1 to 1, up)"},
        {App::AF_ROTATION, "Rotation (radians)"},
        {App::AF_SCALE, "Scale"},
        {App::AF_OPACITY, "Opacity (0 to 1)"},
        {App::AF_START, "Start beat (empty: always)"},
        {App::AF_END, "End beat (empty: never)"},
        {App::AF_COLOUR, "Colour (#rrggbbaa)"},
        {App::AF_CENTRE, "Centre colour (empty: corners' average)"},
    };
    // Track sits beside Name; the rest get a row each
    for (int i = 0, row = 0; i < App::AF_COUNT; i++) {
        const int f = fields[i].field;
        const bool keyable = f >= App::AF_X && f <= App::AF_OPACITY;
        const bool beside = f == App::AF_TRACK, narrow = f == App::AF_NAME;
        if (!beside && i > 0) row++;
        const float y = 114.0f + row * 40;
        const Rect r = beside ? Rect{230, y, 70, 18} : Rect{8, y, keyable ? 246.0f : narrow ? 214.0f : 292.0f, 18};
        Widget* box = insp->add(textBox(r, fields[i].label, &app.animEdit.fields[f]));
        box->maxLen = 300;
        box->textColor = {1, 1, 1};
        box->onCommit = [&app, f](Widget&) { app.animCommitField(f); };
        box->visibleFn = [&app, f] {   // point shapes are one colour: no centre colour
            const anim::Shape* s = app.animSelected();
            return s && !(f == App::AF_CENTRE && s->isPointShape());
        };
        if (!keyable) continue;
        // A keyframe at the playhead; lit while there is one there
        const int prop = f - App::AF_X;
        Widget* key = btn({258, y, 42, 18}, "Key", [&app, prop](Widget&) { app.animKeyProperty(prop); });
        key->visibleFn = [&app] { return app.animSelected() != nullptr; };
        key->colorFn = [&app, prop] {
            anim::Shape* s = app.animSelected();
            const bool here = s && App::animProp(*s, prop).findKey(calc_beat(playhead_time)) >= 0;
            return here ? Color{0.55f, 0.45f, 0.1f} : Color{0.20f, 0.20f, 0.22f};
        };
    }

    const size_t shapePageTo = insp->children.size();

    // The last problem, word-wrapped onto two lines (about 40 characters fit)
    const float below0 = 114.0f + (App::AF_COUNT - 1) * 40;   // Track shares Name's row
    for (int line = 0; line < 2; line++) {
        label({8, below0 + line * 18, 290, 16}, [&app, line] {
            const std::string& t = app.animEdit.status;
            size_t cut = t.size();
            if (t.size() > 40) {
                cut = t.rfind(' ', 40);
                if (cut == std::string::npos || cut == 0) cut = 40;
            }
            if (line == 0) return t.substr(0, cut);
            std::string rest = cut < t.size() ? t.substr(cut + (t[cut] == ' ')) : "";
            return rest.size() > 40 ? rest.substr(0, 37) + "..." : rest;
        }, {1.0f, 0.55f, 0.3f});
    }

    const size_t shapePage2From = insp->children.size();

    // The selected keyframe (picked on the strip under the stage)
    auto keySelected = [&app] { return app.animSelectedKey() != nullptr; };
    label({8, below0 + 44, 290, 16}, [&app] {
        const anim::Keyframe* k = app.animSelectedKey();
        if (!k) return std::string();
        char buf[64];
        std::snprintf(buf, sizeof buf, "Key: %s at beat %g", App::animPropName(app.animEdit.keyProp), k->beat);
        return std::string(buf);
    })->visibleFn = keySelected;
    Widget* kv = insp->add(textBox({8, below0 + 84, 160, 18}, "Value", &app.animEdit.keyValueText));
    kv->textColor = {1, 1, 1};
    kv->maxLen = 60;
    kv->onCommit = [&app](Widget&) { app.animCommitKeyValue(); };
    kv->visibleFn = keySelected;
    Widget* ease = btn({176, 84 + below0, 124, 18}, "", [&app](Widget&) { app.animCycleEase(); });
    ease->labelFn = [&app] {
        const anim::Keyframe* k = app.animSelectedKey();
        return std::string("Ease: ") + (k ? anim::easeName(k->ease) : "");
    };
    ease->visibleFn = keySelected;
    label({8, below0 + 106, 290, 16}, [] { return std::string("Del removes the key."); })->visibleFn = keySelected;

    // Help, while no key is selected
    const char* help[] = {
        "Expressions can use beat, t (seconds),",
        "age (since the shape started) and key.",
        "Key: a keyframe at the playhead.",
        "Strip: click seeks (Shift: exact), drag",
        "keys, right-click a key: ease. s / x:",
        "add / remove divisions. Wheel scrolls,",
        "Ctrl+wheel zooms, right-drag pans.",
        "Notes on the shape's Track: ratio, vel,",
        "held (0/1), since (began), rel (ended),",
        "count. vel2: track 2's top note; vel2;2:",
        "the next down (vel;2: the shape's Track).",
    };
    for (int i = 0; i < 11; i++) {
        const char* line = help[i];
        label({8, below0 + 44 + i * 18.0f, 290, 16}, [line] { return std::string(line); })->visibleFn =
            [&app] { return app.animSelectedKey() == nullptr; };
    }

    // Everything above belongs to the Shape tab (the problem line shows on both)
    auto onShapeTab = [&app](Widget* w) {
        auto was = w->visibleFn;
        w->visibleFn = [&app, was] { return app.animEdit.page == 0 && (!was || was()); };
    };
    for (size_t i = shapePageFrom; i < shapePageTo; i++) onShapeTab(insp->children[i].get());
    for (size_t i = shapePage2From; i < insp->children.size(); i++) onShapeTab(insp->children[i].get());

    // ---- The Points tab ----
    auto onPointsTab = [&app] { return app.animEdit.page == 1 && app.animPointShape() != nullptr; };
    auto box = [&](Rect r, const char* text, std::string* value, std::function<void()> commit) {
        Widget* w = insp->add(textBox(r, text, value));
        w->maxLen = 300;
        w->textColor = {1, 1, 1};
        w->onCommit = [commit](Widget&) { commit(); };
        return w;
    };
    box({8, 114, 110, 18}, "Points (3 to 2000)", &app.animEdit.pointsText,
        [&app] { app.animCommitPointCount(); })->visibleFn = onPointsTab;
    Widget* mode = btn({126, 114, 174, 18}, "", [&app](Widget&) { app.animToggleEachPoint(); });
    mode->labelFn = [&app] {
        const anim::Shape* s = app.animPointShape();
        return std::string(s && s->eachPoint ? "Each point its own" : "One formula in i");
    };
    mode->visibleFn = onPointsTab;
    Widget* rule = btn({8, 140, 292, 18}, "", [&app](Widget&) { app.animToggleFillRule(); });
    rule->labelFn = [&app] {
        const anim::Shape* s = app.animPointShape();
        return std::string(s && s->fillRule == anim::FillRule::EvenOdd ? "Fill: even-odd (overlaps cut out)"
                                                                       : "Fill: nonzero (overlaps filled)");
    };
    rule->visibleFn = onPointsTab;

    // One formula
    auto formula = [&app, onPointsTab] {
        const anim::Shape* s = app.animPointShape();
        return onPointsTab() && !s->eachPoint;
    };
    for (int a = 0; a < 2; a++)
        box({8, 194.0f + a * 40, 292, 18}, a ? "y(i)" : "x(i)  (i: 0 to n-1, n: points)", &app.animEdit.pointFormula[a],
            [&app, a] { app.animCommitPointExpr(-1, a); })->visibleFn = formula;

    // Each point its own
    label({8, 172, 290, 16}, [] { return std::string("       x                                y"); })->visibleFn =
        [&app, onPointsTab] { return onPointsTab() && app.animPointShape()->eachPoint; };
    for (int k = 0; k < anim::kMaxEachPoints; k++) {
        auto shown = [&app, onPointsTab, k] {
            const anim::Shape* s = app.animPointShape();
            return onPointsTab() && s->eachPoint && k < s->pointCount;
        };
        const float y = 194.0f + k * 22;
        label({4, y, 20, 18}, [k] { return std::to_string(k); })->visibleFn = shown;
        for (int a = 0; a < 2; a++)
            box({26.0f + a * 138, y, 134, 18}, "", &app.animEdit.pointEach[k][a],
                [&app, k, a] { app.animCommitPointExpr(k, a); })->visibleFn = shown;
    }

    const char* pointsHelp[] = {
        "Point k: the formula with i = k and n =",
        "the number of points, or its own x, y (10",
        "points or fewer). Also beat, ratio, vel...",
        "The Shape tab's x, y... move it all.",
    };
    for (int i = 0; i < 4; i++) {
        const char* line = pointsHelp[i];
        label({8, 424 + i * 18.0f, 290, 16}, [line] { return std::string(line); })->visibleFn = onPointsTab;
    }
}

static void buildUI(App& app) {
    using namespace ui;
    Widget& root = app.ui.root;

    constexpr float MENU_BAR_H = 22.0f;

    // Everything below the menu bar. An invisible container, so the old
    // 75% / 25% split now applies to the space left after the menu bar.
    Widget* content = root.add(panelFn([](const Rect& p) {
        return Rect{p.x, p.y + MENU_BAR_H, p.w, p.h - MENU_BAR_H};
    }, {}, /*fill=*/false));

    // Area under the control panel: track panel on the left, note window on the right
    auto below = [&app](const Rect& p) {
        float top = p.y + p.h * CW_HEIGHT;
        float bottom = p.y + p.h - (app.chainOpen ? std::min(CHAIN_BAR_H, p.h * 0.5f) : 0.0f);
        return Rect{p.x, top, p.w, bottom - top};
    };

    // Note window. Canvas2D draws inside its screen rect.
    // Added first so the control panel draws on top of it, as before.
    app.noteWindow = content->add(panelFn([below, &app](const Rect& p) {
        Rect r = below(p);
        const float inspector = app.animView ? ANIM_PANEL_W : 0.0f;
        return Rect{r.x + TRACK_PANEL_W, r.y, r.w - TRACK_PANEL_W - inspector, r.h};
    }, {0, 0, 0}));
    app.noteWindow->kind  = Kind::Canvas;
    app.noteWindow->inset = 5.0f;

    buildAnimInspector(app, content, below);

    // Track panel
    Widget* tracks = content->add(panelFn([below](const Rect& p) {
        Rect r = below(p);
        return Rect{r.x, r.y, TRACK_PANEL_W, r.h};
    }, {0.08f, 0.08f, 0.09f}));

    Widget* title = tracks->add(button({8, 3, 100, 16}, "Tracks", {}));
    title->fill = false;
    title->textColor = {0.8f, 0.8f, 0.8f};

    app.trackList = tracks->add(panelFn([](const Rect& p) {
        return Rect{p.x, p.y + TRACK_HEADER_H, p.w, p.h - TRACK_HEADER_H - TRACK_FOOTER_H};
    }, {}, /*fill=*/false));

    const struct { const char* label; TrackType type; } adds[] = {
        {"+ Standard", TrackType::Standard},
        {"+ Audio",    TrackType::Audio},
        {"+ Perc",     TrackType::Perc},
    };
    for (int k = 0; k < 3; k++) {
        TrackType type = adds[k].type;
        Widget* b = tracks->add(button({}, adds[k].label,
                                       [&app, type](Widget&) { app.addTrack(type); },
                                       {0.20f, 0.20f, 0.22f}));
        b->textColor = {1, 1, 1};
        b->layoutFn = [k](const Rect& p) {
            float w = (p.w - 16) / 3;
            return Rect{p.x + 4 + k * (w + 4), p.y + p.h - TRACK_FOOTER_H + 4, w, 18};
        };
    }

    // Top: grey border panel, with the dark control window inset inside it
    Widget* border = content->add(panel({0.0f, 0.0f, 1.0f, CW_HEIGHT},
                                        {0.15f, 0.15f, 0.15f}, 2.0f, /*relative=*/true));
    Widget* cw = border->add(panel({0, 0, 1, 1}, {0.01f, 0.03f, 0.07f}, 3.0f, true));

    // Bottom: the signal chain of the current track, toggled from the menu bar
    Widget* chain = content->add(panelFn([](const Rect& p) {
        float h = std::min(CHAIN_BAR_H, p.h * 0.5f);
        return Rect{p.x, p.y + p.h - h, p.w, h};
    }, {0.08f, 0.08f, 0.09f}));
    chain->visibleFn = [&app] { return app.chainOpen; };
    Widget* chainTitle = chain->add(button({8, 2, 900, 16}, "", {}));
    chainTitle->fill = false;
    chainTitle->textColor = {0.8f, 0.8f, 0.8f};
    chainTitle->labelFn = [&app] {
        std::string label = "Signal chain: " + app.track().name;
        if ((int)app.chainCards.size() > app.chainFits()) label += "   (Shift + wheel to scroll along it)";
        return label;
    };
    app.chainList = chain->add(panelFn([](const Rect& p) {
        return Rect{p.x + 6, p.y + CHAIN_TITLE_H, p.w - 12, p.h - CHAIN_TITLE_H - 4};
    }, {}, /*fill=*/false));
 
    // ---- Menu bar (added after `content` so it's on top) ----
    Widget* menuBar = root.add(panelFn([](const Rect& p) {
        return Rect{p.x, p.y, p.w, MENU_BAR_H};
    }, {0.10f, 0.10f, 0.10f}));
 
    // File menu. Item positions are relative to the "File" header.
    Widget* file = menuBar->add(menu({4, 2, 40, 18}, "File"));
    file->add(menuItem({0, 22, 150, 18}, "Export WAV",   [&app](Widget&) { app.exportWav(); }));
    file->add(menuItem({0, 42, 150, 18}, "Save project", [&app](Widget&) { app.openFilePrompt(true); }));
    file->add(menuItem({0, 62, 150, 18}, "Load project", [&app](Widget&) { app.openFilePrompt(false); }));
    file->add(textBox({0, 102, 150, 18}, "Wav name:", &g_settings.wavName,
                      {}, false, {0.85f, 0.85f, 0.85f}));
    file->add(menuItem({0, 122, 150, 18}, "Export MIDI", [](Widget&) {
    export_midi("export.mid", gBeatOctCanvas.beatEvents, g_tempoMap);
}));
    // Latency: JACK's buffer size, and an offset for recorded takes
    Widget* bufBox = file->add(textBox({0, 162, 150, 18}, "Buffer (frames):", &app.bufferText,
                                       {}, false, {0.85f, 0.85f, 0.85f}));
    bufBox->onCommit = [&app](Widget&) { app.commitBufferSize(); };
    Widget* offBox = file->add(textBox({0, 202, 150, 18}, "Rec offset (ms):", &app.recOffsetText,
                                       {}, false, {0.85f, 0.85f, 0.85f}));
    offBox->onCommit = [&app](Widget&) { app.commitRecOffset(); };
    Widget* latInfo = file->add(button({0, 222, 300, 18}, "", {}));   // read-only
    latInfo->color = {0.20f, 0.20f, 0.22f};
    latInfo->textColor = {0.8f, 0.8f, 0.8f};
    latInfo->labelFn = [&app] { return app.latencyInfo(); };

    // Record: arms recording into armed audio tracks and of automation
    Widget* rec = menuBar->add(button({52, 2, 50, 18}, "Rec", [&app](Widget&) { app.toggleRecord(); }));
    rec->textColor = {1, 1, 1};
    rec->colorFn = [&app] {
        return app.recordArmed ? Color{0.80f, 0.12f, 0.12f} : Color{0.22f, 0.22f, 0.24f};
    };
    Widget* autoBtn = menuBar->add(button({108, 2, 130, 18}, "Automation (Tab)",
                                          [&app](Widget&) { app.toggleAutomationMode(); }));
    autoBtn->textColor = {1, 1, 1};
    autoBtn->colorFn = [] {
        return gBeatOctCanvas.autoMode ? Color{0.22f, 0.36f, 0.50f} : Color{0.22f, 0.22f, 0.24f};
    };

    // The global lanes
    auto globalLaneButton = [&](Rect r, const char* label, int lane) {
        Widget* b = menuBar->add(button(r, label, [&app, lane](Widget&) { app.toggleGlobalLane(lane); }));
        b->textColor = {1, 1, 1};
        b->colorFn = [lane] {
            const Canvas2D& c = gBeatOctCanvas;
            return c.autoMode && c.globalLane == lane ? Color{0.22f, 0.36f, 0.50f} : Color{0.22f, 0.22f, 0.24f};
        };
    };
    globalLaneButton({244, 2, 60, 18}, "Tempo", GLOBAL_TEMPO);
    globalLaneButton({310, 2, 100, 18}, "Master gain", GLOBAL_GAIN);

    Widget* chainBtn = menuBar->add(button({416, 2, 110, 18}, "FX chain (b)", [&app](Widget&) { app.toggleChain(); }));
    chainBtn->textColor = {1, 1, 1};
    chainBtn->colorFn = [&app] {
        return app.chainOpen ? Color{0.22f, 0.36f, 0.50f} : Color{0.22f, 0.22f, 0.24f};
    };

    // Words (lyrics) over the notes; w on a note types its word
    Widget* wordsBtn = menuBar->add(button({532, 2, 100, 18}, "Show words",
                                           [](Widget&) { gBeatOctCanvas.showWords = !gBeatOctCanvas.showWords; }));
    wordsBtn->textColor = {1, 1, 1};
    wordsBtn->colorFn = [] {
        return gBeatOctCanvas.showWords ? Color{0.22f, 0.36f, 0.50f} : Color{0.22f, 0.22f, 0.24f};
    };

    Widget* animBtn = menuBar->add(button({638, 2, 90, 18}, "Animation",
                                          [&app](Widget&) { app.animView = !app.animView; }));
    animBtn->textColor = {1, 1, 1};
    animBtn->colorFn = [&app] {
        return app.animView ? Color{0.22f, 0.36f, 0.50f} : Color{0.22f, 0.22f, 0.24f};
    };

    // ---- Control panel, left column ----
    // The slider is the tempo until the tempo lane has points; after that
    // this spot shows the lane's tempo at the playhead.
    Widget* bpm = cw->add(slider({10, 10, 120, 15}, "BPM", &g_baseBpm, 20, 200, 1,
                                 [](Widget&) { gBeatOctCanvas.applyTempo(); }));
    bpm->labelFn = [] { return "BPM: " + std::to_string((int)g_baseBpm); };
    bpm->visibleFn = [] { return g_globalLanes[GLOBAL_TEMPO].points.empty(); };
    Widget* laneBpm = cw->add(button({10, 10, 120, 15}, "", {}));
    laneBpm->fill = false;
    laneBpm->textColor = {1, 1, 1};
    laneBpm->labelFn = [] {
        return "BPM: " + std::to_string((int)std::lround(g_tempoMap.bpmAt(calc_beat(playhead_time)))) + " (lane)";
    };
    laneBpm->visibleFn = [] { return !g_globalLanes[GLOBAL_TEMPO].points.empty(); };

    cw->add(textBox({10, 45, 120, 15}, "Ref. Freq.:", &g_settings.refFreq, [&app](Widget&) {
        if (g_settings.refFreq.empty()) return;
        ref = (float)std::atof(g_settings.refFreq.c_str());
        app.engine.setFrequency(ref);
    }));
 
    cw->add(textBox({140, 25, 120, 15}, "Jump size:", &g_settings.jump, [&app](Widget&) {
        Ratio r;
        if (parseJump(g_settings.jump.c_str(), r)) app.engine.setJump((float)r.num / (float)r.den);
    }));
    cw->add(textBox({140, 60, 120, 15}, "Split size:", &g_settings.split));

    cw->add(textBox({270, 25, 120, 15}, "Harm. Range: ",   &g_settings.harmRange));
    cw->add(textBox({270, 60, 120, 15}, "Alt. H. Range: ", &g_settings.altHarmRange));

    // Pd patch for the current track (not audio tracks)
    auto standardOnly = [] { return true; };   // every kind of track can have a patch
    Widget* pdBox = cw->add(textBox({400, 25, 150, 15}, "Pd patch:", &app.pdPatchText));
    pdBox->maxLen = 63;
    pdBox->onCommit = [&app](Widget&) { app.commitPdPatch(); };
    pdBox->visibleFn = standardOnly;
    cw->add(button({400, 45, 150, 15}, "Edit in Pd", [&app](Widget&) { app.editPdPatch(); }))
        ->visibleFn = standardOnly;
    Widget* pdStatus = cw->add(button({560, 25, 300, 15}, "", {}));   // read-only status line
    pdStatus->fill = false;
    pdStatus->textColor = {0.7f, 0.7f, 0.7f};
    pdStatus->labelFn = [&app] { return app.engine.pd.status; };
    pdStatus->visibleFn = standardOnly;

    // VST3 instrument of the current track (its effects are in the chain bar)
    Widget* inst = cw->add(textBox({610, 45, 140, 15}, "Inst:", &app.vstInstText, {}, /*labelLeft=*/true));
    inst->maxLen = 255;
    inst->onCommit = [&app](Widget&) { app.commitVstInstrument(); };
    cw->add(button({755, 45, 45, 15}, "Edit", [&app](Widget&) { app.editVstInstrument(); }))
        ->labelFn = [&app] { return std::string(app.instrumentEditorOpen() ? "Close" : "Edit"); };
    cw->add(button({1030, 25, 150, 15}, "", [&app](Widget&) { app.cycleTuning(); }))
        ->labelFn = [&app] {
            return std::string("Tuning: ") + vst3::tuningName((vst3::TuningMode)app.track().tuning);
        };

    // Perc tracks: the note their blips play on a VST3 instrument (empty = C2)
    Widget* hitFreq = cw->add(textBox({1125, 45, 60, 15}, "Hit Hz:", &app.freqText[0], {},
                                      /*labelLeft=*/true, {0.8f, 0.7f, 0.3f}));
    hitFreq->visibleFn = [] { return currentTrackType() == TrackType::Perc; };
    hitFreq->onCommit = [&app](Widget&) {
        float hz = (float)std::atof(app.freqText[0].c_str());
        app.profile.settings[0].freq = hz > 0.0f ? hz : 0.0f;
        app.freqText[0] = hz > 0.0f ? app.freqText[0] : "";
        app.sendProfile();
    };

    Widget* metro = cw->add(button({870, 25, 150, 15}, "", [&app](Widget&) {
        app.engine.metronome = !app.engine.metronome;
    }));
    metro->labelFn = [&app] { return std::string("Metronome (k): ") + (app.engine.metronome ? "On" : "Off"); };
    metro->colorFn = [&app] {
        return app.engine.metronome ? Color{0.25f, 0.45f, 0.30f} : Color{0.20f, 0.20f, 0.22f};
    };
    metro->textColor = {1, 1, 1};

    // Oscillator columns
    //for (int k = 0; k < 3; k++) addOscColumn(*cw, app, k, 140.0f + 130.0f * k);
}

// Moves to the folder holding shaders/, so the app works however it's launched:
// its shaders, fonts and patches, and the recordings projects point at, are all
// relative to there. It's the executable's folder or one above it (build/).
static bool enterAppFolder() {
    namespace fs = std::filesystem;
    char* base = SDL_GetBasePath();
    if (!base) return false;
    fs::path dir(base);
    SDL_free(base);
    std::error_code ec;
    for (dir = dir.parent_path();; dir = dir.parent_path()) {   // base ends in '/'
        if (fs::exists(dir / "shaders" / "rect.vert.spv", ec)) {
            fs::current_path(dir, ec);
            return !ec;
        }
        if (dir == dir.parent_path()) return false;
    }
}

// Closes the window and SDL last: declared before the renderer, so it goes
// after it, and the renderer's Vulkan surface never outlives its window.
struct SdlSession {
    SDL_Window* window;
    ~SdlSession() {
        SDL_DestroyWindow(window);
        SDL_Quit();
    }
};

int main(int, char**)
{
    if (!enterAppFolder()) {
        std::fprintf(stderr, "Couldn't find Sonnote's shaders/ folder near the executable.\n");
        return 1;
    }
    computeComplexityOrder(20);
    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        std::fprintf(stderr, "SDL_Init error: %s\n", SDL_GetError());
        return 1;
    }
 
    SDL_Window* window = SDL_CreateWindow(
        "Sonnote",
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        1280, 720,
        SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI
    );
 
    SdlSession sdlSession{window};
    SDL_StartTextInput();   // typed text arrives as SDL_TEXTINPUT, for text boxes and prompts
    VulkanRenderer renderer = VulkanRenderer(window);
 
    AudioEngine engine;
    if (!engine.start()) {
        std::cerr << "Failed to start audio engine." << std::endl;
        return 1;
    }
    std::cout << "Audio engine started." << std::endl;
 
    engine.setFrequency(440.0f);
    engine.setGain(0.4f);
    engine.setWaveform(WaveformType::Sine);
    engine.setADSR({0.2f, 0.2f, 0.7f, 0.025f});   // same values the old buttons produced
 
    gBeatOctCanvas.engine = &engine;
    gBeatOctCanvas.applyTempo();
    App app(engine);
    app.loadAudioSettings();
    buildUI(app);
    // Text boxes measure their text for the caret, wrapping and shortening
    app.ui.measure = [&renderer](const char* t, size_t n) { return renderer.textWidth(t, n, 15.0f); };
    g_tracks.reserve(MAX_TRACKS);
    for (int i = 0; i < 4; i++) app.addTrack(TrackType::Standard);
    app.addTrack(TrackType::Perc);
    app.syncEngine();
    app.selectTrack(0);
 
    renderer.createSpectrogramPipeline();
    gBeatOctCanvas.maxTextureSize = renderer.maxTextureSize();
 
    bool running = true;
    bool quitPrompt = false;   // "save before quitting?" is showing
    Uint32 lastPlayheadDraw = 0;
    bool rerender = true;
    bool ctrl = false;
    int click = 0;
    int dx = 0, dy = 0;
    int sens = 15;
    bool windowActive = true;
    Vec2 hover = {-1.0f, -1.0f};
    std::vector<char> keys;
    float inputFreqSum = 0.0f;
    int inputFreqi = 0;
    STFTMag res;
 
    while (running) {
        if (newAudioIn) {
            std::vector<float> v(audioIn, audioIn + audioBufferSize);
            res = computeSTFT_FFTW(v, engine.sampleRate, audioBufferSize);
            float resFreq = (engine.sampleRate * res.highBin) / audioBufferSize;
            if (!isnan(resFreq)) {
                inputFreqSum += resFreq;
                inputFreqi++;
                if (inputFreqi == 3) {
                    inputFreq = inputFreqSum / 3;
                    rerender = true;
                    inputFreqi = 0;
                    inputFreqSum = 0;
                }
            }
            newAudioOut = true;
            newAudioIn = false;
        }
 
        SDL_Event e;
        keys.clear();
        if (ctrl) keys.push_back('~');
        dx = dy = 0;
 
        while (SDL_PollEvent(&e)) {
            rerender = true;
            switch (e.type) {
            case SDL_QUIT:
                quitPrompt = true;   // ask about saving first
                break;
 
            case SDL_WINDOWEVENT:
                if (e.window.event == SDL_WINDOWEVENT_FOCUS_GAINED) windowActive = true;
                if (e.window.event == SDL_WINDOWEVENT_FOCUS_LOST)   windowActive = false;
                if (e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) renderer.onResize(window);
                if (e.window.event == SDL_WINDOWEVENT_CLOSE &&
                    e.window.windowID == SDL_GetWindowID(window)) quitPrompt = true;
                break;
 
            case SDL_TEXTINPUT:
                if (app.filePrompt.open) {
                    app.filePrompt.path += e.text.text;
                    app.filePrompt.confirmed.clear();
                } else if (gBeatOctCanvas.wordEdit.active && !quitPrompt) {
                    gBeatOctCanvas.wordEditText(e.text.text);
                } else if (!quitPrompt) {
                    app.ui.textInput(e.text.text);   // the focused text box, if any
                }
                break;

            case SDL_MOUSEBUTTONDOWN:
               if (app.filePrompt.open) break;   // Enter or Esc closes it
               if (quitPrompt) { quitPrompt = false; break; }   // a click cancels quitting
               if (e.button.button == SDL_BUTTON_LEFT) {
                 // Any click disarms a track's delete button; clicking it again
                 // right away (see rebuildTrackRows) deletes the track.
                 app.deleteArmedBefore = app.deleteArmed;
                 app.deleteArmed = -1;
                 app.chainArmedBefore = app.chainArmed;
                 app.chainArmed = 0;
                 if (!app.ui.mouseDown((float)e.button.x, (float)e.button.y, e.button.clicks))
                   click = 1;
               } else if (e.button.button == SDL_BUTTON_RIGHT) {
                 if (app.ui.openMenu) app.ui.closeMenu();
                 else click = 2;
               }
               break;
 
            case SDL_MOUSEBUTTONUP:
                click = 0;
                app.ui.mouseUp();
                break;
 
            case SDL_KEYDOWN: {
                SDL_Keycode sym = e.key.keysym.sym;
                char key = sym;

                // The save / load prompt takes every key; text comes from SDL_TEXTINPUT
                if (app.filePrompt.open) {
                  App::FilePrompt& fp = app.filePrompt;
                  if (sym == SDLK_ESCAPE) {
                    fp.open = false;
                    if (fp.quitAfter) quitPrompt = true;   // back to the question
                  } else if (sym == SDLK_RETURN || sym == SDLK_KP_ENTER) {
                    if (app.submitFilePrompt() && fp.quitAfter) running = false;
                  } else if (sym == SDLK_TAB) {
                    app.completeFilePrompt();
                  } else if (sym == SDLK_BACKSPACE && !fp.path.empty()) {
                    // A whole character: UTF-8 continuation bytes are 10xxxxxx
                    while (fp.path.size() > 1 && (fp.path.back() & 0xC0) == 0x80) fp.path.pop_back();
                    fp.path.pop_back();
                    fp.confirmed.clear();
                  }
                  break;
                }

                // Quit prompt: Enter saves and quits, Esc quits, anything else cancels
                if (quitPrompt) {
                  if (sym == SDLK_RETURN || sym == SDLK_KP_ENTER) {
                    quitPrompt = false;
                    app.openFilePrompt(true, /*quitAfter=*/true);
                  }
                  else if (sym == SDLK_ESCAPE) running = false;
                  else if (sym != SDLK_LSHIFT && sym != SDLK_RSHIFT && sym != SDLK_LCTRL &&
                           sym != SDLK_RCTRL && sym != SDLK_LALT && sym != SDLK_RALT) quitPrompt = false;
                  break;
                }

                // While the word box is open it takes every key; text comes from SDL_TEXTINPUT
                if (gBeatOctCanvas.wordEdit.active) {
                  Canvas2D& c = gBeatOctCanvas;
                  if (sym == SDLK_ESCAPE) c.wordEdit = {};
                  else if (sym == SDLK_RETURN || sym == SDLK_KP_ENTER) c.commitWordEdit();
                  else if (sym == SDLK_TAB) c.commitWordEdit((e.key.keysym.mod & KMOD_SHIFT) ? -1 : 1);
                  else if (sym == SDLK_BACKSPACE) c.wordEditBackspace();
                  break;
                }

                // While the note gain box is open it takes every key
                if (gBeatOctCanvas.gainEdit.active) {
                  if (sym == SDLK_ESCAPE) { gBeatOctCanvas.cancelGainEdit(); break; }
                  int k = sym;
                  if (sym == SDLK_KP_ENTER)                     k = '\r';
                  else if (sym >= SDLK_KP_1 && sym <= SDLK_KP_9) k = '1' + (sym - SDLK_KP_1);
                  else if (sym == SDLK_KP_0)                    k = '0';
                  else if (sym == SDLK_KP_PERIOD)               k = '.';
                  else if (sym == SDLK_KP_MINUS)                k = '-';
                  else if (sym == SDLK_KP_PLUS)                 k = '+';
                  gBeatOctCanvas.gainEditKey(k);
                  break;
                }

                // While the parameter picker is open it takes every key (to filter)
                if (gBeatOctCanvas.picker.open) {
                  if (sym == SDLK_ESCAPE) { gBeatOctCanvas.picker = {}; break; }
                  if (sym == SDLK_TAB) { app.toggleAutomationMode(); break; }
                  gBeatOctCanvas.pickerKey(sym == SDLK_KP_ENTER ? '\r' : (int)sym);
                  break;
                }

                if (key == SDLK_ESCAPE) {
                  if (app.ui.focused) app.ui.blur();
                  else if (gBeatOctCanvas.cancelEdit()) {}   // stop trimming / moving a clip
                  else if (app.ui.openMenu) app.ui.closeMenu();
                  else if (gBeatOctCanvas.clearSelection()) {}
                  else if (vst3::editorsOpen()) vst3::closeAllEditors();
                  else if (gBeatOctCanvas.autoMode) app.toggleAutomationMode();
                  else quitPrompt = true;   // ask about saving first
                  break;
                }
                if (sym == SDLK_LCTRL) { ctrl = true; break; }

                // Ctrl+Z undoes the last note edit, Ctrl+Shift+Z / Ctrl+Y redoes it
                if ((e.key.keysym.mod & KMOD_CTRL) && !app.ui.focused && (sym == SDLK_z || sym == SDLK_y)) {
                  if (sym == SDLK_y || (e.key.keysym.mod & KMOD_SHIFT)) gBeatOctCanvas.redo();
                  else gBeatOctCanvas.undo();
                  break;
                }

                // Editing a text box: arrows, Home and End move its caret (Ctrl: by word)
                if (app.ui.focused) {
                    using Nav = ui::UI::Nav;
                    const bool word = e.key.keysym.mod & KMOD_CTRL;
                    bool took = false;
                    switch (sym) {
                        case SDLK_LEFT:  took = app.ui.navigate(word ? Nav::WordLeft : Nav::Left); break;
                        case SDLK_RIGHT: took = app.ui.navigate(word ? Nav::WordRight : Nav::Right); break;
                        case SDLK_UP:    took = app.ui.navigate(Nav::Up); break;
                        case SDLK_DOWN:  took = app.ui.navigate(Nav::Down); break;
                        case SDLK_HOME:  took = app.ui.navigate(Nav::Home); break;
                        case SDLK_END:   took = app.ui.navigate(Nav::End); break;
                        default: break;
                    }
                    if (took) break;
                }

                // Up / Down grow / shrink the perc or audio strip under the
                // cursor; with Shift they move the current track instead.
                // (Arrow keycodes don't fit in a char, so keep them away from
                // the text boxes and keys.)
                if (sym == SDLK_UP || sym == SDLK_DOWN || sym == SDLK_LEFT || sym == SDLK_RIGHT) {
                  app.deleteArmed = -1;
                  if (!app.ui.focused && (sym == SDLK_UP || sym == SDLK_DOWN)) {
                    int dir = sym == SDLK_UP ? 1 : -1;
                    if (e.key.keysym.mod & KMOD_SHIFT) app.moveTrack(-dir);
                    else gBeatOctCanvas.resizeSubPanel(dir);
                  }
                  break;
                }

                // Typing into a text box shouldn't also trigger shortcuts
                if (app.ui.keyDown(key)) break;
 
                keys.push_back(key);
                if (hotkeyTrack(key) != -1) {
                    app.selectTrack(hotkeyTrack(key));
                } else if (key == 'n') {
                    engine.toggleFreeze();
                } else if (key == 'k') {
                    engine.metronome = !engine.metronome;
                } else if (key == 'b') {
                    app.toggleChain();
                } else if (key == '\t') {
                    app.toggleAutomationMode();
                } else if (key == ' ' && app.animView) {
                    play_triggered_from_space = true;   // the note canvas, which handles it otherwise, isn't drawn
                } else if (sym == SDLK_DELETE && app.animView) {
                    app.animDelete();   // the selected key, or else the shape
                }
                break;
            }
 
            case SDL_KEYUP:
                if (e.key.keysym.sym == SDLK_LCTRL) ctrl = false;
                break;
 
            case SDL_MOUSEMOTION: {
                int dw, dh;
                SDL_Vulkan_GetDrawableSize(window, &dw, &dh);
                float mx = (float)e.motion.x, my = (float)e.motion.y;
                app.ui.mouseMove(mx);
                if (!app.ui.openMenu && !app.ui.dragging && app.noteWindow->screen.contains(mx, my))
                    hover = {mx, (float)dh - my};       // canvas expects y-up pixels
                else
                    hover = {-1.0f, -1.0f};
                break;
            }
 
            case SDL_MOUSEWHEEL: {
                int mx, my;
                SDL_GetMouseState(&mx, &my);
                if (!app.ui.openMenu && app.trackList->screen.contains((float)mx, (float)my)) {
                    int steps = e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? e.wheel.y : -e.wheel.y;
                    app.scrollTracks(steps);
                    break;
                }
                {
                    int flip = e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -1 : 1;
                    if (!app.ui.openMenu && app.chainWheel((float)mx, (float)my, -e.wheel.y * flip, e.wheel.x * flip,
                                                           (SDL_GetModState() & KMOD_SHIFT) != 0))
                        break;
                }
                dx = e.wheel.x * sens;
                dy = e.wheel.y * sens;
                if (e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED) { dx = -dx; dy = -dy; }
                break;
            }
            }
        }
 
        if (play_triggered_from_space) {
            play_triggered_from_space = false;
            if (app.playing) app.stopPlayback();
            else app.startPlayback();
        }

        // The playhead was moved by hand. A take has to stay in one piece, so
        // recording carries on from where it is.
        if (seek_triggered) {
            seek_triggered = false;
            rerender = true;   // the note area drew its playhead before the key was seen
            if (app.playing && !app.recording) app.sendPosition();
            else if (app.playing) engine.pd.status = "Stop recording to move the playhead";
        }
        if (loop_changed) {
            loop_changed = false;
            rerender = true;
            if (app.playing && !app.recording)
                engine.setLoop(calc_beat(loop_start_time), loop_end < 0.0f ? -1.0 : (double)calc_beat(loop_end));
        }

        // The playhead follows playback, at about the screen's frame rate
        if (app.playing) {
            playhead_time = calc_time((float)engine.playheadBeat());
            if (SDL_GetTicks() - lastPlayheadDraw >= 16) {
                lastPlayheadDraw = SDL_GetTicks();
                rerender = true;
            }
        }
 
        if (tuner_triggered) {
            engine.toggleTuner();
            tuner_triggered = false;
        }

        if (app.pollRecording()) {
            rerender = true;
            gBeatOctCanvas.finishLiveSpectrogram(app.lastTakeFile);
        } else if (app.recording && engine.recordingActive()) {
            auto [x, n, pass] = app.livePass();
            gBeatOctCanvas.updateLiveSpectrogram(renderer, x, n, pass, calc_time((float)engine.recordStartBeat()));
        } else if (!app.recording && !app.finishingTake) {
            gBeatOctCanvas.idleLiveSpectrogram();
        }

        {   // reload patches whose Pd editor window was closed
            std::string before = engine.pd.status;
            engine.pd.poll();
            if (engine.pd.status != before) rerender = true;
        }
        {   // plugin windows, and the plugins' own timers
            bool wereOpen = vst3::editorsOpen();
            vst3::idle();
            if (vst3::editorsOpen() != wereOpen) rerender = true;   // Edit / Close buttons
        }
        if (gBeatOctCanvas.pollSpectrogram(renderer)) {
            rerender = true;
            if (!gBeatOctCanvas.notice.empty()) {
                engine.pd.status = gBeatOctCanvas.notice;
                gBeatOctCanvas.notice.clear();
            }
        }
        engine.syncPluginControllers();   // so they show automated values
        if (app.pollAutomation()) rerender = true;
        app.syncFaders();
 
        if (windowActive && rerender) {
            renderer.vertices.clear();
            int dw, dh;
            SDL_Vulkan_GetDrawableSize(window, &dw, &dh);
 
            if (app.tracksChanged) rebuildTrackRows(app);
            if (app.chainOpen) {
                rebuildChain(app);
                refreshChain(app);
            }
            app.ui.layout((float)dw, (float)dh);
            if (app.chainOpen) app.scrollChain(0);
            app.ui.draw(renderer, (float)dh);
 
            const ui::Rect& s = app.noteWindow->screen;
            CurrentBox screenNw{ s.x, (float)dh - (s.y + s.h), s.x + s.w, (float)dh - s.y };
 
            app.pruneRecordings();   // clips deleted by whatever happened since the last frame
            if (app.animView) {
                // The picture is a function of the playhead, so it moves with
                // playback (redrawn at ~60 fps above) and follows seeking.
                app.drawAnimView(renderer, screenNw, hover, click, keys, dx, dy);
            } else {
                char* jump  = g_settings.jump.data();
                char* split = g_settings.split.data();
                gBeatOctCanvas.draw(renderer, screenNw, hover, click, keys, jump, split, dx, dy);
                if (!gBeatOctCanvas.notice.empty()) {
                    engine.pd.status = gBeatOctCanvas.notice;
                    gBeatOctCanvas.notice.clear();
                }
            }
            drawMargin(renderer, screenNw);
            renderer.nextLayer();
            app.ui.drawOverlay(renderer, (float)dh);   // dropdowns on top of everything

            if (app.filePrompt.open) {   // centred over the note window
                const App::FilePrompt& fp = app.filePrompt;
                const float w = 620, h = 96;
                const size_t maxChars = 80;   // what fits in w; long text shows its tail
                auto tail = [](const std::string& t, size_t n) {
                    return t.size() > n ? "..." + t.substr(t.size() - n + 3) : t;
                };
                auto& labels = gBeatOctCanvas.laneLabels;   // the renderer keeps char*s until the frame is drawn
                float x = (screenNw.x1 + screenNw.x2) / 2 - w / 2;
                float y = (screenNw.y1 + screenNw.y2) / 2 - h / 2;
                renderer.addRect(x - 2, y - 2, w + 4, h + 4, 1.0f, 0.55f, 0.1f);
                renderer.addRect(x, y, w, h, 0.12f, 0.12f, 0.13f);
                // Relative paths start in the app's folder, wherever it was launched from
                labels.push_back(std::string(fp.saving ? "Save project as" : "Load project from") + " (from " +
                                 tail(std::filesystem::current_path().string(), maxChars - 30) + "):");
                renderer.addText(labels.back().c_str(), x + 10, y + h - 22, 15.0f, glm::vec4(1.0f, 1.0f, 1.0f, 1.0f));
                renderer.addRect(x + 8, y + 40, w - 16, 22, 0.03f, 0.03f, 0.04f);
                labels.push_back(tail(fp.path, maxChars) + "_");
                renderer.addText(labels.back().c_str(), x + 12, y + 45, 13.0f, glm::vec4(1.0f, 1.0f, 1.0f, 1.0f));
                if (!fp.message.empty()) {
                    labels.push_back(tail(fp.message, maxChars));
                    renderer.addText(labels.back().c_str(), x + 10, y + 24, 13.0f, glm::vec4(1.0f, 0.6f, 0.3f, 1.0f));
                }
                renderer.addText("Enter: confirm    Tab: complete path    Esc: cancel", x + 10, y + 7, 13.0f,
                                 glm::vec4(0.8f, 0.8f, 0.8f, 1.0f));
            } else if (quitPrompt) {   // centred over the note window
                const float w = 520, h = 58;
                float x = (screenNw.x1 + screenNw.x2) / 2 - w / 2;
                float y = (screenNw.y1 + screenNw.y2) / 2 - h / 2;
                renderer.addRect(x - 2, y - 2, w + 4, h + 4, 1.0f, 0.55f, 0.1f);
                renderer.addRect(x, y, w, h, 0.12f, 0.12f, 0.13f);
                renderer.addText("Quit Sonnote? Unsaved changes will be lost.", x + 10, y + h - 22, 15.0f,
                                 glm::vec4(1.0f, 1.0f, 1.0f, 1.0f));
                renderer.addText("Enter: save and quit    Esc: quit without saving    Other: cancel",
                                 x + 10, y + 10, 13.0f, glm::vec4(0.8f, 0.8f, 0.8f, 1.0f));
            }
 
            renderer.updateVertexData();
            renderer.drawFrame(std::floor(screenNw.x1), std::floor(screenNw.y1),
                               std::floor(screenNw.x2 - screenNw.x1),
                               std::floor(screenNw.y2 - screenNw.y1));
            rerender = false;
        } else {
            // Plugin windows animate from vst3::idle(), so keep it coming often
            SDL_Delay(vst3::editorsOpen() ? 10 : 50);
        }
    }
 
    app.pruneRecordings(false);   // undo history ends here
    engine.stop();
    return 0;
}
