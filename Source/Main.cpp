#include <future>
#include <set>
#include <map>
#include <array>
#include <juce_audio_utils/juce_audio_utils.h>
#define TSF_IMPLEMENTATION
#include <tsf.h>
#include <bitset>
#include <complex>
using namespace juce;

// ---- pencatat waktu muat: %APPDATA%/PCAWaktuLoad.txt (hanya 60 detik pertama) ----
static const uint32 appStart = Time::getMillisecondCounter();
struct Stopwatch {
    String what; uint32 t0 = Time::getMillisecondCounter();
    Stopwatch(const String& w) : what(w) {}
    ~Stopwatch() {
        const uint32 now = Time::getMillisecondCounter();
        if (now - appStart > 60000) return;
        static bool first = true;
        const auto f = File::getSpecialLocation(File::userApplicationDataDirectory).getChildFile("PCAWaktuLoad.txt");
        if (first) { first = false; f.deleteFile(); }
        f.appendText("mulai " + String((int) (t0 - appStart)) + " ms, lama " + String((int) (now - t0)) + " ms : " + what + "\n");
    }
};

#if JUCE_WINDOWS   // untuk menutup aplikasi seketika (tanpa membongkar VST satu per satu)
extern "C" __declspec(dllimport) void* __stdcall GetCurrentProcess();
extern "C" __declspec(dllimport) int __stdcall TerminateProcess(void*, unsigned int);
extern "C" __declspec(dllimport) int __stdcall OpenClipboard(void*);
extern "C" __declspec(dllimport) int __stdcall CloseClipboard();
extern "C" __declspec(dllimport) int __stdcall GetClipboardFormatNameA(unsigned int, char*, int);
extern "C" __declspec(dllimport) unsigned int __stdcall EnumClipboardFormats(unsigned int);
extern "C" __declspec(dllimport) void* __stdcall GetClipboardData(unsigned int);
extern "C" __declspec(dllimport) void* __stdcall GlobalLock(void*);
extern "C" __declspec(dllimport) int __stdcall GlobalUnlock(void*);
extern "C" __declspec(dllimport) size_t __stdcall GlobalSize(void*);
#endif

enum Section { Intro, MainA, MainB, Fill, Ending };
static const char* sectionNames[] = { "INTRO", "MAIN A", "MAIN B", "FILL", "ENDING" };
static const int drumNotes[] = { 36, 38, 42 };     // kick, snare, hi-hat

static File exprFile(const String& path) {
    return File::getSpecialLocation(File::userDocumentsDirectory).getChildFile("V Arranger/Instrument/PCAExpr" + String::toHexString(path.hashCode64()) + ".txt");
}
// satu kali MIDI learn berlaku untuk semua SWAM, kecuali Violin dan Viola
static bool sharedSwam(const String& path) { return path.containsIgnoreCase("SWAM") && !path.containsIgnoreCase("Violin") && !path.containsIgnoreCase("Viola"); }
static File swamExprFile() { return exprFile({}).getSiblingFile("PCAExprSWAM.txt"); }
static int savedExpr(const String& path, int fallback) { const auto f = sharedSwam(path) && swamExprFile().existsAsFile() ? swamExprFile() : exprFile(path); const int cc = f.existsAsFile() ? f.loadFileAsString().getIntValue() : fallback; return cc < 0 && sharedSwam(path) ? 73 : cc; }   // 73 = bawaan fader, tanpa MIDI learn

// Info VST disimpan ke file supaya plugin tidak perlu dipindai ulang tiap aplikasi dibuka
static File descFile(const String& path) { return exprFile(path).getSiblingFile("PCADesc" + String::toHexString(path.hashCode64()) + ".xml"); }
static bool describe(VST3PluginFormat& vst3, const String& path, PluginDescription& out) {
    const String stamp(File(path).getLastModificationTime().toMilliseconds());
    if (auto x = parseXML(descFile(path)))
        if (x->getStringAttribute("stamp") == stamp)
            if (auto* c = x->getFirstChildElement()) if (out.loadFromXml(*c)) return true;
    OwnedArray<PluginDescription> found; vst3.findAllTypesForFile(found, path);
    for (auto* d : found) if (d->isInstrument) {
        out = *d;
        XmlElement x("VST"); x.setAttribute("stamp", stamp); x.addChildElement(d->createXml().release());
        descFile(path).getParentDirectory().createDirectory(); x.writeTo(descFile(path));
        return true;
    }
    return false;
}

// MASTER: pemoles suara akhir -> EQ, stereo lebar, kompresor, saturasi hangat, limiter
struct Master {
    bool on = true; float warm = 0.4f, clear = 0.4f, width = 0.3f, glue = 0.3f;   // 0..1
    IIRFilter f[2][5], side; double rate = 44100; float env = 0.0f, lim = 1.0f;
    void update() {
        auto gain = [](float db) { return Decibels::decibelsToGain(db); };
        for (auto& c : f) {
            c[0].setCoefficients(IIRCoefficients::makeHighPass(rate, 28.0));                                  // buang gemuruh
            c[1].setCoefficients(IIRCoefficients::makeLowShelf(rate, 110.0, 0.7, gain(5.0f * warm)));         // tebal
            c[2].setCoefficients(IIRCoefficients::makePeakFilter(rate, 320.0, 1.0, gain(-3.0f * clear)));     // kurangi keruh
            c[3].setCoefficients(IIRCoefficients::makePeakFilter(rate, 3200.0, 0.8, gain(1.5f * clear)));     // jelas
            c[4].setCoefficients(IIRCoefficients::makeHighShelf(rate, 9000.0, 0.7, gain(4.0f * clear)));      // berkilau
        }
        side.setCoefficients(IIRCoefficients::makeHighPass(rate, 150.0));   // bass tetap di tengah
    }
    void prepare(double r) { rate = r; update(); for (auto& c : f) for (auto& x : c) x.reset(); side.reset(); env = 0.0f; lim = 1.0f; }
    void process(float* l, float* r, int n) {
        if (!on) return;
        for (auto& x : f[0]) x.processSamples(l, n);
        for (auto& x : f[1]) x.processSamples(r, n);
        const float att = 1.0f - std::exp(-1.0f / (float) (0.02 * rate)), rel = 1.0f - std::exp(-1.0f / (float) (0.2 * rate));
        const float slope = 1.0f - 1.0f / (1.0f + 2.0f * glue), makeup = Decibels::decibelsToGain(4.0f * glue);
        const float threshold = Decibels::decibelsToGain(-18.0f), drive = 0.1f + 0.7f * warm;
        for (int i = 0; i < n; ++i) {
            const float mid = 0.5f * (l[i] + r[i]);
            float s = 0.5f * (l[i] - r[i]);
            s += side.processSingleSampleRaw(s) * 0.6f * width;
            float a = mid + s, b = mid - s;
            const float level = jmax(std::abs(a), std::abs(b));
            env += (level - env) * (level > env ? att : rel);
            const float g = (env > threshold ? std::pow(env / threshold, -slope) : 1.0f) * makeup;
            a = std::tanh(a * g * drive) / drive;
            b = std::tanh(b * g * drive) / drive;
            const float peak = jmax(std::abs(a), std::abs(b)), need = peak > 0.97f ? 0.97f / peak : 1.0f;
            lim = need < lim ? need : lim + (need - lim) * rel;
            l[i] = a * lim; r[i] = b * lim;
        }
    }
};

// ---- EDIT DRUM: setelan tiap bagian drum ----
struct DrumSet {
    float vol = 0, low = 0, mid = 0, high = 0, len = 0;   // dB, dB, dB, dB, detik (0 = asli)
    bool plain() const { return vol == 0 && low == 0 && mid == 0 && high == 0 && len == 0; }
};
// ---- choke otomatis crash Addictive Drums 2 (peta bawaan AD2: 77/79/81 pukul, 78/80/82 choke) ----
static constexpr double crashSeconds = 1.5;   // ubah di sini untuk memanjangkan / memendekkan crash
struct AutoChoke {
    bool on = false; int left[3] { -1, -1, -1 };   // sisa sampel sebelum choke, -1 = tidak ada
    void reset(bool active) { on = active; for (auto& l : left) l = -1; }
    void run(MidiBuffer& midi, int n, int after) {
        if (!on) return;
        MidiBuffer add; int at[3] { left[0], left[1], left[2] };
        auto choke = [&add](int c, int pos) { add.addEvent(MidiMessage::noteOn(1, 78 + c * 2, 1.0f), pos); add.addEvent(MidiMessage::noteOff(1, 78 + c * 2), pos); };
        for (const auto meta : midi) {
            const auto m = meta.getMessage(); const int k = m.getNoteNumber() - 77;
            if (!m.isNoteOn() || k < 0 || k > 4 || k % 2 != 0) continue;
            const int c = k / 2;
            if (at[c] >= 0 && at[c] < meta.samplePosition) choke(c, at[c]);
            at[c] = meta.samplePosition + after;   // dipukul lagi: hitung dari awal
        }
        for (int c = 0; c < 3; ++c) {
            if (at[c] >= 0 && at[c] < n) { choke(c, at[c]); at[c] = -1; }
            left[c] = at[c] < 0 ? -1 : at[c] - n;
        }
        midi.addEvents(add, 0, -1, 0);
    }
};
static constexpr int drumPieces = 18;   // indeks 18 = EQ seluruh track (untuk VST)
static const char* pieceNames[] = { "Kick", "Rimshot", "Snare", "Clap", "Tom 1", "Tom 2", "Tom 3", "Tom 4", "Tom 5", "HH Close", "HH Pedal", "HH Open", "Crash", "Ride", "Ride Bell", "Splash", "China", "Lain-lain" };
static const int pieceKeys[] = { 36, 37, 38, 39, 50, 48, 47, 45, 41, 42, 44, 46, 49, 51, 53, 55, 52, 54 };   // nada untuk tes bunyi
static int drumPiece(int key) {   // peta General MIDI
    switch (key) {
        case 35: case 36: return 0;  case 37: return 1;  case 38: case 40: return 2;  case 39: return 3;
        case 50: return 4;  case 48: return 5;  case 47: return 6;  case 45: return 7;  case 41: case 43: return 8;
        case 42: return 9;  case 44: return 10; case 46: return 11; case 49: case 57: return 12;
        case 51: case 59: return 13; case 53: return 14; case 55: return 15; case 52: return 16;
        default: return 17;
    }
}
static void setTone(IIRFilter (&f)[2][3], const DrumSet& d, double rate) {
    for (auto& c : f) {
        c[0].setCoefficients(IIRCoefficients::makeLowShelf(rate, 200.0, 0.7, Decibels::decibelsToGain(d.low)));
        c[1].setCoefficients(IIRCoefficients::makePeakFilter(rate, 1000.0, 0.8, Decibels::decibelsToGain(d.mid)));
        c[2].setCoefficients(IIRCoefficients::makeHighShelf(rate, 5000.0, 0.7, Decibels::decibelsToGain(d.high)));
    }
}

class Engine : public AudioIODeviceCallback {
public:
    MidiMessageCollector collector;
    MidiKeyboardState keys;
    std::atomic<int> split { 60 }, trans { 0 }, oct { 0 };
    std::atomic<bool> playing { false }, acmp { false }, syncStart { true }, syncStop { false };
    std::atomic<int> section { MainA }, pending { -1 }, root { 0 }, type { 0 }, tempo { 110 };
    std::atomic<int> fingering { 0 }, bassNote { -1 };   // 0 = fingered, 1 = multi finger, 2 = fingered on bass
    void wake() { const ScopedLock l(lock); restoreLevel(); }
    std::atomic<bool> drum[2][3][16] {};

    AudioPluginInstance* vst[3] {};
    MidiBuffer vmidi[3]; AudioBuffer<float> vbuf; int block = 512;
    std::atomic<int> exprCC[3], exprVal[3], wire[3][2];
    std::atomic<bool> on[3];
    std::bitset<128> down;
    float ring[2048] {}; std::atomic<int> ringPos { 0 };
    std::atomic<bool> learning[3];
    std::atomic<float> energy[12] {};
    std::vector<int> mapped, midiHits; std::map<int, uint32> lastHit; bool midiLearning = false;   // dijaga oleh lock
    IIRFilter eqFilter[2][6]; float eqDb[6] {};
    float fadeGain = 1.0f, fadeStep = 0.0f;
    Master master;
    void setMaster(bool active, float warm, float clear, float width, float glue) {
        const ScopedLock l(lock);
        master.on = active; master.warm = warm; master.clear = clear; master.width = width; master.glue = glue; master.update();
    }
    void updateEq() {
        for (int c = 0; c < 2; ++c) {
            const double freq[] = { 60.0, 150.0, 400.0, 1000.0, 3500.0, 10000.0 };
            for (int n = 0; n < 6; ++n) {
                const float gain = Decibels::decibelsToGain(eqDb[n]);
                eqFilter[c][n].setCoefficients(n == 0 ? IIRCoefficients::makeLowShelf(rate, 90.0, 0.7, gain)
                    : n == 5 ? IIRCoefficients::makeHighShelf(rate, 8000.0, 0.7, gain)
                             : IIRCoefficients::makePeakFilter(rate, freq[n], 1.0, gain));
            }
        }
    }
    void setEq(int band, float db) { const ScopedLock l(lock); eqDb[band] = db; updateEq(); }
    void listen(std::vector<int> ids, bool learn) { const ScopedLock l(lock); mapped = std::move(ids); midiLearning = learn; }
    std::vector<int> takeHits() { const ScopedLock l(lock); std::vector<int> h; h.swap(midiHits); return h; }
    void fadeIn()  { start(); const ScopedLock l(lock); fadeGain = 0.0f; fadeStep = 1.0f / (float) (4.0 * rate); }
    void fadeOut() { const ScopedLock l(lock); fadeStep = -1.0f / (float) (4.0 * rate); }
    void pad(int key) { const ScopedLock l(lock); restoreLevel(); note(9, key, 0.9f); }
    void quiet(int p) {
        for (auto& h : hold[p]) h = 0;
        vmidi[p].addEvent(MidiMessage::controllerEvent(1, 64, 0), 0);
        vmidi[p].addEvent(MidiMessage::allNotesOff(1), 0);
    }
    bool swam[3] {}, tSwam[22] {}; int tCC[22] {}, tVal[22] {};
    bool mirror[3] {};   // SWAM selain Violin/Viola: expression dikirim juga ke CC fader
    bool moved[3] {}, fresh[3] {}; int kick[3] {};   // moved: fader sudah digerakkan; kick: sisa waktu "membangunkan" expression
    // Kirim expression dengan nilai yang berubah, supaya SWAM membacanya walau fader belum disentuh
    void nudge(int p) {
        const int v = exprVal[p];
        vmidi[p].addEvent(MidiMessage::controllerEvent(1, 11, jmax(0, v - 1)), 0);
        vmidi[p].addEvent(MidiMessage::controllerEvent(1, 11, v), 1);
    }
    std::atomic<int> pos16 { 0 };   // posisi 1/16 dalam bar (style bawaan)
    void sendExpr(int p) { const ScopedLock l(lock); if (vst[p] && (swam[p] || exprCC[p] >= 0)) { vmidi[p].addEvent(MidiMessage::controllerEvent(1, 11, exprVal[p].load()), 0); kick[p] = (int) (rate * 6.0); } }
    void resetExpr() { const ScopedLock l(lock); for (auto& v : tVal) v = 100; }
    void relearn(const String& name, int cc) { const ScopedLock l(lock); for (int t = 0; t < 22; ++t) if (tvst[t] && tvst[t]->getName() == name) tCC[t] = cc; }
    void clearFx(int p) { const ScopedLock l(lock); auto& f = vfx[p]; f.rv.reset(); for (auto& d : f.d) std::fill(d.begin(), d.end(), 0.0f); f.p = 0; }
    void setVst(int p, AudioPluginInstance* v) {
        clearFx(p); if (v && v != vst[p]) { const ScopedLock l(lock); v->reset(); }
        swam[p] = v && v->getName().containsIgnoreCase("SWAM");
        mirror[p] = v && sharedSwam(v->getName());
        if (v && (v->getSampleRate() != rate || v->getBlockSize() < block)) v->prepareToPlay(rate, block);
        const bool ad2 = v && v->getName().containsIgnoreCase("Addictive Drums");
        const ScopedLock l(lock); vst[p] = v; vmidi[p].clear(); vChoke[p].reset(ad2); quiet(p);
        if (v && exprCC[p] >= 0) vmidi[p].addEvent(MidiMessage::controllerEvent(1, 11, exprVal[p]), 0);
        kick[p] = v ? (int) (rate * 6.0) : 0; fresh[p] = v != nullptr;   // diulang selama 6 detik
    }
    // Style Creator: tiap track memakai channel 10 ke atas (track 16 = metronome)
    std::atomic<int> creatorTrack { -1 };
    std::atomic<bool> external { false };   // true: not dimainkan dari style Creator
    struct Head : AudioPlayHead {
        std::atomic<double> bpm { 110.0 }, ppq { 0.0 }; std::atomic<bool> playing { false };
        Optional<PositionInfo> getPosition() const override {
            PositionInfo i; i.setBpm(bpm.load()); i.setPpqPosition(ppq.load()); i.setIsPlaying(playing.load());
            i.setTimeSignature(TimeSignature { 4, 4 }); i.setTimeInSeconds(ppq.load() * 60.0 / bpm.load()); return i;
        }
    } head;
    struct Fx { bool own = false; Reverb rv; std::vector<float> d[2]; int p = 0; bool rev = false, dly = false; float revAmt = 0.5f, dlyAmt = 0.5f; } fx[22];
    double sampleRate() const { return rate; }
    Fx vfx[3]; std::atomic<float> vfxAmt[3][3];   // reverb, delay untuk VST LEFT / RH 1 / RH 2
    AudioPluginInstance* tvst[22] {}; MidiBuffer tmidi[22]; float tgain[22] {};
    AutoChoke tChoke[22], vChoke[3];
    void setTrackVst(int t, AudioPluginInstance* v) {
        const int cc = v ? savedExpr(v->getPluginDescription().fileOrIdentifier, -1) : -1;
        tSwam[t] = v && v->getName().containsIgnoreCase("SWAM"); tCC[t] = cc; tVal[t] = 100;
        if (v && (v->getSampleRate() != rate || v->getBlockSize() < block)) v->prepareToPlay(rate, block);
        const bool ad2 = v && v->getName().containsIgnoreCase("Addictive Drums");
        const ScopedLock l(lock); tvst[t] = v; tmidi[t].clear(); tChoke[t].reset(ad2);
    }
    void setFx(int t, bool rev, bool dly, float ra, float da) {
        const ScopedLock l(lock); auto& f = fx[t]; f.revAmt = ra; f.dlyAmt = da;
        Reverb::Parameters rp; rp.dryLevel = 0.5f; rp.wetLevel = 0.4f * ra; f.rv.setParameters(rp);
        if ((rev || dly) && !f.own && !banks.empty()) {
            for (auto& b : banks) { tsf_channel_note_off_all(b->hand, 10 + t); b->fx[t] = makeCopy(b->hand); }
            f.own = true;
        }
        if (rev && !f.rev) { f.rv.setSampleRate(rate); f.rv.reset(); }
        if (dly && !f.dly) { for (auto& d : f.d) d.assign((size_t) (rate * 0.375), 0.0f); f.p = 0; }
        f.rev = rev; f.dly = dly;
    }
    void fxRun(Fx& f, float* a, float* b, int n) {
        if (f.dly && !f.d[0].empty())
            for (int i = 0; i < n; ++i) {
                float* c[] = { a + i, b + i };
                for (int k = 0; k < 2; ++k) { const float x = f.d[k][f.p]; f.d[k][f.p] = *c[k] + x * 0.4f; *c[k] += x * 0.8f * f.dlyAmt; }
                f.p = (f.p + 1) % (int) f.d[0].size();
            }
        if (f.rev) f.rv.processStereo(a, b, n);
    }
    void cSetup(int t, int preset, float db, bool drums) {
        const ScopedLock l(lock); if (t < 22) tgain[t] = db <= -26.0f ? 0.0f : Decibels::decibelsToGain(db);
        if (banks.empty()) return;
        int local = preset;
        const int b = locate(local);
        if (b != trBank[t]) { if (auto* old = trackSynth(t)) tsf_channel_note_off_all(old, 10 + t); trBank[t] = b; }
        if (t < 16) for (int i = 0; i < drumPieces; ++i) updatePiece(t, i);
        auto* f = trackSynth(t); if (!f) return;
        if (local >= 0) tsf_channel_set_presetindex(f, 10 + t, local);
        else tsf_channel_set_presetnumber(f, 10 + t, 0, drums ? 1 : 0);
        tsf_channel_set_volume(f, 10 + t, db <= -26.0f ? 0.0f : Decibels::decibelsToGain(db));
    }
    std::bitset<128> tsounding[22]; int keyTrack[128] {}; std::atomic<int> inVel[128] {};
    struct Ctl { int track, type, val; };   // type: 0 bend, 1 mod wheel, 2 sustain
    std::vector<Ctl> ctl; bool sus[22] {}; std::bitset<128> susHeld[22];
    std::vector<Ctl> takeCtl() { const ScopedLock l(lock); std::vector<Ctl> c; c.swap(ctl); return c; }
    // ---- jadwal not: dibunyikan tepat pada sampelnya oleh thread audio ----
    std::atomic<int64> clock { 0 };   // jumlah sampel yang sudah diputar
    enum { dueOff, dueReset, dueCtl, dueOn };   // urutan kalau waktunya sama
    struct Due { int64 at; int kind, track, key; float val; int id; };   // id: not asal (untuk ganti chord)
    std::vector<Due> due; int ofs = 0;   // ofs: posisi event di dalam blok audio (untuk VST)
    void schedule(int64 at, int kind, int t, int key, float val, int id = 0) {
        const ScopedLock l(lock); const Due d { at, kind, t, key, val, id };
        due.insert(std::upper_bound(due.begin(), due.end(), d, [](const Due& a, const Due& b) { return a.at != b.at ? a.at < b.at : a.kind < b.kind; }), d);
    }
    void flush(int t) { const ScopedLock l(lock); due.erase(std::remove_if(due.begin(), due.end(), [t](const Due& d) { return d.track == t; }), due.end()); }
    bool retune(int id, int key, bool onlyWaiting) {   // true: Note On belum berbunyi
        const ScopedLock l(lock); bool waiting = false;
        for (auto& d : due) if (d.id == id && d.kind == dueOn) waiting = true;
        if (waiting || !onlyWaiting) for (auto& d : due) if (d.id == id) d.key = key;
        return waiting;
    }
    void runDue(int64 now, int offset) {
        size_t n = 0; ofs = offset;
        for (; n < due.size() && due[n].at <= now; ++n) {
            const auto d = due[n];
            if (d.kind == dueOn) cNote(d.track, d.key, d.val); else if (d.kind == dueOff) cNote(d.track, d.key, 0);
            else if (d.kind == dueCtl) cEvent(d.track, d.key, (int) d.val); else ctrlReset(d.track);
        }
        due.erase(due.begin(), due.begin() + (std::ptrdiff_t) n); ofs = 0;
    }
    // bagian drum yang diubah dibunyikan lewat salinan SoundFont sendiri supaya bisa di-EQ dan dipendekkan
    struct Piece { tsf* syn = nullptr; int bank = -1; IIRFilter f[2][3]; int64 age = 0; };
    Piece piece[16][drumPieces]; DrumSet drumSet[16][drumPieces + 1]; IIRFilter trackTone[16][2][3];
    void closePiece(Piece& p) { if (p.syn) tsf_close(p.syn); p.syn = nullptr; }
    void updatePiece(int t, int i) {
        auto& p = piece[t][i]; const auto& d = drumSet[t][i];
        if (d.plain() || banks.empty()) { closePiece(p); return; }
        if (!p.syn || p.bank != trBank[t]) {
            closePiece(p); p.bank = trBank[t]; p.syn = makeCopy(banks[(size_t) p.bank]->hand);
            if (p.syn) tsf_channel_set_presetnumber(p.syn, 10 + t, 0, 1);
        }
        setTone(p.f, d, rate);
    }
    void setDrum(int t, int i, const DrumSet& d) {
        const ScopedLock l(lock); drumSet[t][i] = d;
        if (i < drumPieces) updatePiece(t, i); else setTone(trackTone[t], d, rate);
    }
    bool hasPiece(int t) const { if (t < 16) for (auto& p : piece[t]) if (p.syn) return true; return false; }
    void renderPieces(int t, int len) {   // hasil ditambahkan ke mix
        for (int i = 0; i < drumPieces; ++i) {
            auto& p = piece[t][i]; if (!p.syn) continue;
            const auto& d = drumSet[t][i];
            tsf_render_float(p.syn, tmp.data(), len, 0);
            float* c[] = { tmp.data(), tmp.data() + len };
            for (int ch = 0; ch < 2; ++ch) for (auto& f : p.f[ch]) f.processSamples(c[ch], len);
            const float gain = Decibels::decibelsToGain(d.vol);
            const double limit = d.len * rate, tail = 0.08 * rate;
            for (int n = 0; n < len; ++n) {
                const double over = d.len > 0 ? (double) (p.age + n) - limit : 0.0;
                const float g = gain * (over <= 0 ? 1.0f : (float) jmax(0.0, 1.0 - over / tail));
                mix[(size_t) n] += c[0][n] * g; mix[(size_t) (len + n)] += c[1][n] * g;
            }
            p.age += len;
        }
    }
    void cEvent(int t, int type, int val) {
        const ScopedLock l(lock);
        trackControl(t, type == 0 ? MidiMessage::pitchWheel(1, val) : MidiMessage::controllerEvent(1, type == 1 ? 1 : 64, val));
    }
    void ctrlReset(int t) {
        const ScopedLock l(lock); releaseSus(t); bend[t] = 8192; mod[t] = 0;
        if (tvst[t]) { tmidi[t].addEvent(MidiMessage::pitchWheel(1, 8192), ofs); tmidi[t].addEvent(MidiMessage::controllerEvent(1, 64, 0), ofs);
            if (tCC[t] != 1) tmidi[t].addEvent(MidiMessage::controllerEvent(1, 1, 0), ofs); }
        else if (auto* f = trackSynth(t)) tsf_channel_set_pitchwheel(f, 10 + t, 8192);
    }
    void releaseSus(int t) {
        sus[t] = false;
        if (auto* f = trackSynth(t)) for (int k = 0; k < 128; ++k) if (susHeld[t][(size_t) k]) tsf_channel_note_off(f, 10 + t, k);
        susHeld[t].reset();
    }
    void cNote(int t, int key, float vel) {
        const ScopedLock l(lock); if (banks.empty()) return;
        tsounding[t].set((size_t) key, vel > 0);
        const int part16 = t < 16 ? drumPiece(key) : -1;
        if (tvst[t] && vel > 0 && part16 >= 0) vel = jmin(1.0f, vel * Decibels::decibelsToGain(drumSet[t][part16].vol));   // VST: volume lewat velocity
        if (tvst[t]) { if (vel > 0 && (tSwam[t] || tCC[t] >= 0)) tmidi[t].addEvent(MidiMessage::controllerEvent(1, 11, tVal[t]), ofs); tmidi[t].addEvent(vel > 0 ? MidiMessage::noteOn(1, key, vel) : MidiMessage::noteOff(1, key), ofs); return; }
        auto* f = trackSynth(t); if (!f) return;
        if (part16 >= 0 && piece[t][part16].syn) {
            auto& p = piece[t][part16];
            if (vel > 0) {
                const int preset = tsf_channel_get_preset_index(f, 10 + t);
                if (preset >= 0) tsf_channel_set_presetindex(p.syn, 10 + t, preset);
                tsf_channel_set_volume(p.syn, 10 + t, tgain[t]); p.age = 0; tsf_channel_note_on(p.syn, 10 + t, key, vel);
            } else tsf_channel_note_off(p.syn, 10 + t, key);
            return;
        }
        if (t == 16 && vel > 0) tsf_channel_set_presetnumber(f, 26, 0, 1);
        if (vel > 0) susHeld[t].reset((size_t) key); else if (sus[t]) { susHeld[t].set((size_t) key); return; }
        if (vel > 0) tsf_channel_note_on(f, 10 + t, key, vel); else tsf_channel_note_off(f, 10 + t, key);
    }
    void cOff(int t) {
        const ScopedLock l(lock); flush(t);
        if (t != 16 && t != 17) ctrlReset(t);
        if (tvst[t]) {   // SWAM mengabaikan All Notes Off, jadi kirim Note Off satu per satu
            for (int k = 0; k < 128; ++k) if (tsounding[t][(size_t) k]) tmidi[t].addEvent(MidiMessage::noteOff(1, k), 0);
            tmidi[t].addEvent(MidiMessage::controllerEvent(1, 64, 0), 0);
            tmidi[t].addEvent(MidiMessage::allNotesOff(1), 0);
        }
        tsounding[t].reset();
        if (t < 16) for (auto& p : piece[t]) if (p.syn) tsf_note_off_all(p.syn);
        if (tvst[t]) tmidi[t].addEvent(MidiMessage::pitchWheel(1, 8192), 0);
        auto* f = trackSynth(t);
        if (f) { tsf_channel_midi_control(f, 10 + t, 64, 0); tsf_channel_note_off_all(f, 10 + t); }
        if (t != 16 && t != 17) { bend[t] = 8192; mod[t] = 0; if (f) tsf_channel_set_pitchwheel(f, 10 + t, 8192); }
    }
    void power(int p, bool b) {
        const int ch[] = { 3, 0, 4 };
        const ScopedLock l(lock); on[p] = b;
        if (!b) { quiet(p); if (auto* f = synth(ch[p])) tsf_channel_note_off_all(f, ch[p]); }
    }
    // Trill (tremolo) mandolin untuk RH 1 dan RH 2, diatur mod wheel
    std::atomic<bool> trillBank { false }; int trillAmt = 0; double trillWait = 0; float hold[3][128] {}; bool trilling = false;
    bool trillUp = false;   // true: nada sedang dilepas sebelum petikan berikutnya
    void trillSend(bool down) {
        trilling = true;
        for (int p : { 1, 2 }) for (int k = 0; k < 128; ++k) if (hold[p][k] > 0 && on[p])
            part(p, p == 1 ? 0 : 4, down ? MidiMessage::noteOn(1, k, hold[p][k]) : MidiMessage::noteOff(1, k));
        trilling = false;
    }
    void trillRun(int n) {
        const double step32 = rate * 60.0 / tempo / 8.0;   // tetap 1/32 mengikuti tempo style
        bool any = false; for (int p : { 1, 2 }) for (float v : hold[p]) any = any || (v > 0 && on[p]);
        if (!trillBank || trillAmt < 8 || !any) { if (trillUp) trillSend(true); trillUp = false; trillWait = step32; return; }
        trillWait -= n;
        if (!trillUp && trillWait <= step32 * 0.25) { trillSend(false); trillUp = true; }
        else if (trillUp && trillWait <= 0) { trillSend(true); trillUp = false; trillWait += step32; }
    }
    // Audio loop per pad, panjangnya (ketukan) dikunci ke tempo style
    struct Loop { AudioBuffer<float> buf; double pos = 0, beats = 4; float gain = 0.8f; bool on = false; } loop[4];
    void setLoop(int i, AudioBuffer<float>&& b, double beats) { const ScopedLock l(lock); loop[i].on = false; loop[i].beats = beats; loop[i].buf = std::move(b); }
    bool toggleLoop(int i) { const ScopedLock l(lock); auto& x = loop[i]; if (x.buf.getNumSamples() == 0) return false; x.on = !x.on; x.pos = 0; restoreLevel(); return true; }
    void mixLoops(float* const* out, int chans, int n) {
        for (auto& x : loop) {
            const int len = x.buf.getNumSamples(); if (!x.on || len == 0) continue;
            const double inc = len / (x.beats * 60.0 / tempo * rate);
            for (int i = 0; i < n; ++i) {
                for (int c = 0; c < jmin(2, chans); ++c) out[c][i] += x.gain * x.buf.getSample(jmin(c, x.buf.getNumChannels() - 1), (int) x.pos);
                if ((x.pos += inc) >= len) x.pos -= len;
            }
        }
    }
    void part(int p, int ch, const MidiMessage& m) {
        if (!trilling && m.isNoteOnOrOff()) hold[p][m.getNoteNumber()] = m.isNoteOn() ? m.getFloatVelocity() : 0.0f;
        if (vst[p]) { auto c = m; c.setChannel(1); if (m.isNoteOn() && (swam[p] || exprCC[p] >= 0)) vmidi[p].addEvent(MidiMessage::controllerEvent(1, 11, exprVal[p].load()), 0); vmidi[p].addEvent(c, 0); if (m.isNoteOn() && fresh[p]) { fresh[p] = false; kick[p] = (int) rate; } if (m.isNoteOn()) energy[m.getNoteNumber() % 12] = m.getFloatVelocity(); }
        else note(ch, m.getNoteNumber(), m.getFloatVelocity());
    }
    // Daftar preset gabungan: SoundFont pertama dulu, lalu yang ditambahkan (nomor lama tidak bergeser)
    StringArray presets() {
        const ScopedLock l(lock); StringArray a;
        for (size_t b = 0; b < banks.size(); ++b) {
            auto* f = banks[b]->hand;
            for (int i = 0; i < tsf_get_presetcount(f); ++i)
                a.add(String(tsf_get_presetname(f, i)) + (b == 0 ? String() : " [" + banks[b]->file.getFileNameWithoutExtension() + "]"));
        }
        return a;
    }
    StringArray fontPaths() { const ScopedLock l(lock); StringArray a; for (auto& b : banks) a.add(b->file.getFullPathName()); return a; }
    void setPreset(int ch, int index) {
        const ScopedLock l(lock);
        if (banks.empty() || index < 0) return;
        const int b = locate(index); if (index < 0) return;
        if (b != chBank[ch]) { tsf_channel_note_off_all(synth(ch), ch); chBank[ch] = b; }
        tsf_channel_set_presetindex(synth(ch), ch, index);
        tsf_channel_set_volume(synth(ch), ch, vol[ch]);
    }
    Engine() { for (int p = 0; p < 3; ++p) { exprCC[p] = -1; exprVal[p] = 100; wire[p][0] = 0; wire[p][1] = 1; on[p] = p == 1; learning[p] = false; vfxAmt[p][0] = 0.0f; vfxAmt[p][1] = 0.0f; vfxAmt[p][2] = 0.0f; } std::fill(bend, bend + 22, 8192); resetPattern(); std::fill(sent, sent + 128, -1); }
    void setVolume(int ch, float db) {
        const ScopedLock l(lock);
        vol[ch] = db <= -26.0f ? 0.0f : Decibels::decibelsToGain(db);
        if (auto* f = synth(ch)) tsf_channel_set_volume(f, ch, vol[ch]);
    }
    void panic() {
        stop();
        const ScopedLock l(lock);
        for (int p = 0; p < 3; ++p) quiet(p);
        down.reset();
        held.clear();
        pedal = false; bend[17] = 8192; mod[17] = 0; applyPitch(17, 0);
        for (int ch : { 0, 3, 4 }) if (auto* f = synth(ch)) tsf_channel_midi_control(f, ch, 64, 0);
        for (int c = 0; c < 10; ++c) if (auto* f = synth(c)) tsf_channel_note_off_all(f, c);
        for (int t = 0; t < 16; ++t) { cOff(t); if (auto* f = trackSynth(t)) tsf_channel_note_off_all(f, 10 + t); }   // track style: SoundFont dan VST ikut diam
    }
    void resetPattern() {
        for (int v = 0; v < 2; ++v)
            for (int n = 0; n < 16; ++n) {
                drum[v][0][n] = n % 8 == 0 || (v == 1 && n == 10);
                drum[v][1][n] = n % 8 == 4;
                drum[v][2][n] = v == 1 || n % 2 == 0;
            }
    }
    ~Engine() override { closeBanks(); }

    // Menambah SoundFont; yang sudah dimuat tetap ada
    // baca + urai file SF2; tidak menyentuh Engine, jadi aman dijalankan di thread terpisah
    static tsf* readFont(const File& file) {
        MemoryBlock data;
        if (!file.loadFileAsData(data)) return nullptr;
        return tsf_load_memory(data.getData(), (int) data.getSize());
    }
    bool load(const File& file, tsf* ready = nullptr) {
        { const ScopedLock l(lock); for (auto& b : banks) if (b->file == file) { if (ready) tsf_close(ready); return true; } }
        auto* f = ready != nullptr ? ready : readFont(file);
        if (f == nullptr) return false;
        auto* st = tsf_copy(f);   // memakai sampel yang sama, memori tidak jadi dua kali
        if (st == nullptr) { tsf_close(f); return false; }
        for (auto* t : { f, st }) { tsf_set_output(t, TSF_STEREO_UNWEAVED, (int) rate, -6.0f); tsf_set_max_voices(t, 256); }
        tsf_channel_set_presetnumber(f, 0, 0, 0);
        tsf_channel_set_presetnumber(st, 1, 33, 0);
        tsf_channel_set_presetnumber(st, 2, 4, 0);
        tsf_channel_set_presetnumber(st, 9, 0, 1);
        tsf_channel_set_presetnumber(f, 3, 48, 0);
        tsf_channel_set_presetnumber(f, 4, 48, 0);
        auto bank = std::make_unique<Bank>();
        bank->file = file; bank->hand = f; bank->style = st;
        const ScopedLock l(lock);
        for (int t = 0; t < 22; ++t) if (fx[t].own) bank->fx[t] = makeCopy(f);
        for (int c = 0; c < 10; ++c) {
            auto* s = c == 1 || c == 2 || c == 9 ? st : f;
            tsf_channel_set_volume(s, c, vol[c]);
        }
        banks.push_back(std::move(bank));
        return true;
    }
    void clearFonts() {
        panic();
        const ScopedLock l(lock);
        closeBanks();
        std::fill(chBank, chBank + 10, 0); std::fill(trBank, trBank + 22, 0);
        for (auto& f : fx) f.own = false;
    }
    void start() { const ScopedLock l(lock); fadeGain = 1.0f; fadeStep = 0.0f; step = 0; pos16 = 0; wait = 0; playing = true; }
    void stop()  { const ScopedLock l(lock); fadeGain = 1.0f; fadeStep = 0.0f; playing = false; for (auto& x : loop) x.on = false; pending = -1; release(); if (section == Intro || section == Ending || section == Fill) section = MainA; }

    void audioDeviceAboutToStart(AudioIODevice* d) override {
        const ScopedLock l(lock);
        rate = d->getCurrentSampleRate();
        updateEq();
        master.prepare(rate);
        for (auto& c : eqFilter) for (auto& f : c) f.reset();
        collector.reset(rate);
        for (int t = 0; t < 16; ++t) {
            setTone(trackTone[t], drumSet[t][drumPieces], rate);
            for (int i = 0; i < drumPieces; ++i) if (auto& p = piece[t][i]; p.syn) { tsf_set_output(p.syn, TSF_STEREO_UNWEAVED, (int) rate, -6.0f); setTone(p.f, drumSet[t][i], rate); }
        }
        for (auto& f : vfx) { f.rv.setSampleRate(rate); f.rv.reset(); for (auto& d : f.d) d.assign((size_t) (rate * 0.375), 0.0f); f.p = 0; }
        tmp.resize(16384); mix.resize(16384);
        block = d->getCurrentBufferSizeSamples();
        for (auto& v : vst) if (v) v->prepareToPlay(rate, block);
        for (auto* v : tvst) if (v) v->prepareToPlay(rate, block);
        for (auto& b : banks) {
            for (auto* t : { b->hand, b->style }) tsf_set_output(t, TSF_STEREO_UNWEAVED, (int) rate, -6.0f);
            for (auto* t : b->fx) if (t) tsf_set_output(t, TSF_STEREO_UNWEAVED, (int) rate, -6.0f);
        }
    }
    void audioDeviceStopped() override {}

    void audioDeviceIOCallbackWithContext(const float* const*, int, float* const* out, int chans, int n,
                                          const AudioIODeviceCallbackContext&) override {
        for (int c = 0; c < chans; ++c) FloatVectorOperations::clear(out[c], n);
        const ScopedNoDenormals noDenormals;
        MidiBuffer midi;
        collector.removeNextBlockOfMessages(midi, n);
        keys.processNextMidiBuffer(midi, 0, n, true);
        const ScopedLock l(lock);
        for (const auto meta : midi) handle(meta.getMessage());
        trillRun(n);
        if (chans < 1) return;
        for (int done = 0; done < n;) {
            const int64 now = clock.load() + done;
            runDue(now, done);
            if (playing && wait <= 0) tick();
            int len = jmin(n - done, 4096);
            if (!due.empty()) len = (int) jlimit((int64) 1, (int64) len, due.front().at - now);
            if (playing) len = jmin(len, jmax(1, (int) std::ceil(wait)));
            if (std::any_of(mod, mod + 22, [](int v) { return v > 0; })) {
                len = jmin(len, 256);
                lfo = std::fmod(lfo + len * 5.5 / rate, 1.0);
                const double vib = std::sin(lfo * MathConstants<double>::twoPi);
                for (int i = 0; i < 22; ++i) if (mod[i] > 0) applyPitch(i, vib);
            }
            if (!banks.empty()) {
                auto addOut = [&](const float* src) { for (int c = 0; c < jmin(2, chans); ++c) FloatVectorOperations::add(out[c] + done, src + c * len, len); };
                for (auto& b : banks) { tsf_render_float(b->hand, tmp.data(), len, 0); addOut(tmp.data()); }
                FloatVectorOperations::clear(mix.data(), len * 2);
                for (auto& b : banks) { tsf_render_float(b->style, tmp.data(), len, 0); FloatVectorOperations::add(mix.data(), tmp.data(), len * 2); }
                for (int c = 0; c < 2; ++c) for (auto& f : eqFilter[c]) f.processSamples(mix.data() + c * len, len);
                addOut(mix.data());
                for (int t = 0; t < 22; ++t) if (!tvst[t] && (fx[t].own || hasPiece(t))) {
                    FloatVectorOperations::clear(mix.data(), len * 2);
                    if (fx[t].own) for (auto& b : banks) if (b->fx[t]) { tsf_render_float(b->fx[t], tmp.data(), len, 0); FloatVectorOperations::add(mix.data(), tmp.data(), len * 2); }
                    if (t < 16) renderPieces(t, len);
                    if (fx[t].own) fxRun(fx[t], mix.data(), mix.data() + len, len);
                    addOut(mix.data());
                }
            }
            if (playing) wait -= len;
            done += len;
        }
        clock += n;
        const int chOf[] = { 3, 0, 4 };
        for (int p = 0; p < 3; ++p) {
            if (vst[p]) {
                vbuf.setSize(jmax(2, vst[p]->getTotalNumInputChannels(), vst[p]->getTotalNumOutputChannels()), n, false, false, true);
                vbuf.clear();
                if (kick[p] > 0 && (swam[p] || exprCC[p] >= 0)) {
                    const int half = jmax(1, (int) (rate * 0.5)), before = kick[p];
                    kick[p] = jmax(0, before - n);
                    if (before / half != kick[p] / half) nudge(p);
                }
                if (const int cc = exprCC[p]; mirror[p] && cc >= 0 && cc != 11) {   // SWAM bisa memakai CC 11 atau CC fader
                    MidiBuffer extra;
                    for (const auto meta : vmidi[p]) { const auto m = meta.getMessage(); if (m.isControllerOfType(11)) extra.addEvent(MidiMessage::controllerEvent(1, cc, m.getControllerValue()), meta.samplePosition); }
                    vmidi[p].addEvents(extra, 0, -1, 0);
                }
                vChoke[p].run(vmidi[p], n, (int) (rate * crashSeconds));
                vst[p]->processBlock(vbuf, vmidi[p]);
                auto& f = vfx[p]; const float ra = vfxAmt[p][0]; f.dlyAmt = vfxAmt[p][1]; f.rev = ra > 0; f.dly = f.dlyAmt > 0;
                Reverb::Parameters rp; rp.dryLevel = 0.5f; rp.wetLevel = 0.4f * ra; f.rv.setParameters(rp);
                fxRun(f, vbuf.getWritePointer(0), vbuf.getWritePointer(1), n);
                for (int c = 0; c < 2; ++c) {
                    int w = wire[p][c];
                    if (w >= chans) w = c;
                    if (w >= 0 && w < chans) FloatVectorOperations::addWithMultiply(out[w], vbuf.getReadPointer(c), vol[chOf[p]], n);
                }
            }
            vmidi[p].clear();
        }
        if (head.playing) head.ppq = head.ppq.load() + n / rate * head.bpm.load() / 60.0;
        for (int t = 0; t < 22; ++t) if (auto* v = tvst[t]) {
            vbuf.setSize(jmax(2, v->getTotalNumInputChannels(), v->getTotalNumOutputChannels()), n, false, false, true);
            vbuf.clear(); tChoke[t].run(tmidi[t], n, (int) (rate * crashSeconds)); v->processBlock(vbuf, tmidi[t]); tmidi[t].clear();
            if (t < 16 && !drumSet[t][drumPieces].plain()) for (int c = 0; c < 2; ++c) for (auto& f : trackTone[t][c]) f.processSamples(vbuf.getWritePointer(c), n);
            fxRun(fx[t], vbuf.getWritePointer(0), vbuf.getWritePointer(1), n);
            for (int c = 0; c < jmin(2, chans); ++c) FloatVectorOperations::addWithMultiply(out[c], vbuf.getReadPointer(c), tgain[t], n);
        }
        if (chans > 1) master.process(out[0], out[1], n);
        mixLoops(out, chans, n);
        bool faded = false;
        if (fadeStep != 0.0f || fadeGain < 1.0f)
            for (int i = 0; i < n; ++i) {
                fadeGain = jlimit(0.0f, 1.0f, fadeGain + fadeStep);
                for (int c = 0; c < chans; ++c) out[c][i] *= fadeGain;
                if (fadeStep < 0 && fadeGain <= 0) faded = true;
                if (fadeGain >= 1.0f && fadeStep > 0) fadeStep = 0;
            }
        if (faded) { stop(); fadeGain = 0.0f; }   // tetap senyap sampai dimainkan lagi
        for (int i = 0; i < n; ++i) { const int w = ringPos; ring[w] = 0.5f * (out[0][i] + out[chans > 1 ? 1 : 0][i]); ringPos = (w + 1) % 2048; }
    }

private:
    CriticalSection lock;
    // satu Bank untuk tiap file SoundFont
    struct Bank { File file; tsf* hand = nullptr;   // suara tangan (LEFT, RH 1, RH 2)
        tsf* style = nullptr;                       // suara style (channel 1, 2, 9), hanya ini yang lewat EQ
        tsf* fx[22] {}; };                          // salinan untuk track ber-efek
    std::vector<std::unique_ptr<Bank>> banks;
    int chBank[10] {}, trBank[22] {};
    // indeks 0..15 track Creator, 17 = tangan (LEFT, RH 1, RH 2)
    int bend[22], mod[22] {}; double lfo = 0; bool pedal = false;
    // TinySoundFont tidak punya mod wheel, jadi vibrato dibuat lewat pitch wheel
    void applyPitch(int i, double vib) {
        const int v = jlimit(0, 16383, bend[i] + roundToInt(vib * mod[i] * 1600.0 / 127.0));
        if (i == 17) { for (int ch : { 0, 3, 4 }) if (auto* f = synth(ch)) tsf_channel_set_pitchwheel(f, ch, v); }
        else if (auto* f = trackSynth(i)) tsf_channel_set_pitchwheel(f, 10 + i, v);
    }
    void trackControl(int t, const MidiMessage& m) {
        if (tvst[t]) { auto c = m; c.setChannel(1);
            if (m.isController() && (m.getControllerNumber() == tCC[t] || (tSwam[t] && m.getControllerNumber() == 11))) { tVal[t] = m.getControllerValue(); c = MidiMessage::controllerEvent(1, 11, tVal[t]); }
            tmidi[t].addEvent(c, ofs); return; }
        if (m.isPitchWheel()) { bend[t] = m.getPitchWheelValue(); applyPitch(t, 0); }
        else if (m.isController() && m.getControllerNumber() == 1) { mod[t] = m.getControllerValue(); applyPitch(t, 0); }
        else if (m.isController() && m.getControllerNumber() == 64) { if (m.getControllerValue() >= 64) sus[t] = true; else releaseSus(t); }
        else if (m.isController()) if (auto* f = trackSynth(t)) tsf_channel_midi_control(f, 10 + t, m.getControllerNumber(), m.getControllerValue());
    }
    tsf* synth(int ch) const {
        if (banks.empty()) return nullptr;
        auto& b = *banks[(size_t) chBank[ch]];
        return ch == 1 || ch == 2 || ch == 9 ? b.style : b.hand;
    }
    tsf* trackSynth(int t) const {
        if (banks.empty()) return nullptr;
        auto& b = *banks[(size_t) trBank[t]];
        return fx[t].own ? b.fx[t] : b.hand;
    }
    // nomor preset gabungan -> bank; index diubah jadi nomor di bank itu (-1 kalau tidak ada)
    int locate(int& index) const {
        if (index >= 0)
            for (size_t b = 0; b < banks.size(); ++b) {
                const int n = tsf_get_presetcount(banks[b]->hand);
                if (index < n) return (int) b;
                index -= n;
            }
        index = -1; return 0;
    }
    tsf* makeCopy(tsf* source) const {
        auto* c = tsf_copy(source);
        if (c) { tsf_set_max_voices(c, 256); tsf_set_output(c, TSF_STEREO_UNWEAVED, (int) rate, -6.0f); }
        return c;
    }
    void closeBanks() {
        for (auto& t : piece) for (auto& p : t) closePiece(p);
        for (auto& b : banks) { for (auto* t : b->fx) if (t) tsf_close(t); tsf_close(b->style); tsf_close(b->hand); }
        banks.clear();
    }
    double rate = 44100, wait = 0;
    int step = 0, bass = -1, sent[128];
    float vol[10] { 1, 1, 1, 0, 0, 1, 1, 1, 1, 1 };
    Array<int> chordOn, held;
    std::vector<float> tmp, mix;

    void note(int ch, int key, float vel) { if (vel > 0) energy[key % 12] = vel; if (auto* f = synth(ch)) tsf_channel_note_on(f, ch, key, vel); }
    void off(int ch, int key) { if (auto* f = synth(ch)) tsf_channel_note_off(f, ch, key); }
    void release() {
        if (bass >= 0) off(1, bass);
        for (int k : chordOn) off(2, k);
        chordOn.clearQuick(); bass = -1;
    }
    void restoreLevel() { if (fadeGain <= 0.0f) { fadeGain = 1.0f; fadeStep = 0.0f; } }
    bool control(const MidiMessage& m) {
        int type = 0, number = 0; bool press = false;
        if (m.isNoteOnOrOff()) { type = 0x90; number = m.getNoteNumber(); press = m.isNoteOn(); }
        else if (m.isController()) { type = 0xb0; number = m.getControllerNumber(); press = m.getControllerValue() > 0; }
        else if (m.isProgramChange()) { type = 0xc0; number = m.getProgramChangeNumber(); press = true; }
        else return false;
        const int id = ((type | (m.getChannel() - 1)) << 8) | number;
        const bool known = std::find(mapped.begin(), mapped.end(), id) != mapped.end();
        if (m.isController() && (known || midiLearning)) {   // satu ketukan = satu aksi
            if (!press) lastHit.erase(id);
            else { const auto now = Time::getMillisecondCounter(); const auto it = lastHit.find(id); press = it == lastHit.end() || now - it->second > 150; lastHit[id] = now; }
        }
        if (press && (known || midiLearning)) { midiHits.push_back(id); return true; }
        return known;
    }
    void handle(const MidiMessage& m) {
        if (control(m)) return;
        if (m.isController() && m.getControllerNumber() == 64) pedal = m.getControllerValue() >= 64;
        if (const int t = creatorTrack; t >= 0 && (m.isController() || m.isPitchWheel() || m.isChannelPressure() || m.isAftertouch())) {
            if (ctl.size() < 2048) {
                if (m.isPitchWheel()) ctl.push_back({ t, 0, m.getPitchWheelValue() });
                else if (m.isController() && (m.getControllerNumber() == 1 || m.getControllerNumber() == 64)) ctl.push_back({ t, m.getControllerNumber() == 1 ? 1 : 2, m.getControllerValue() });
            }
            trackControl(t, m); return; }
        if (creatorTrack >= 0 && m.isNoteOnOrOff()) {   // lembar 2: RH 1 dll. tidak berbunyi
            const int n = m.getNoteNumber();   // Note Off selalu ke track tempat Note On dibunyikan
            if (m.isNoteOn()) { keyTrack[n] = creatorTrack; inVel[n] = m.getVelocity(); }
            cNote(keyTrack[n], n, m.isNoteOn() ? m.getFloatVelocity() : 0.0f); return; }
        if (m.isNoteOn()) restoreLevel();
        const int k = m.getNoteNumber();
        if (m.isNoteOn()) {
            down.set(k);
            if (k < split) {
                sent[k] = jlimit(0, 127, k + trans + 12 * oct);
                auto low = m; low.setNoteNumber(sent[k]);
                if (on[0]) part(0, 3, low); else if (!acmp && on[1]) part(1, 0, low);
                if (acmp) { held.addIfNotAlreadyThere(k); detect(); }
            } else {
                sent[k] = jlimit(0, 127, k + trans + 12 * oct);
                auto t = m; t.setNoteNumber(sent[k]);
                if (on[1]) part(1, 0, t);
                if (on[2]) part(2, 4, t);
            }
        } else if (m.isNoteOff()) {
            const int key = sent[k] >= 0 ? sent[k] : k;
            for (auto& b : vmidi) b.addEvent(MidiMessage::noteOff(1, key), 0);
            for (auto& h : hold) h[key] = 0;
            off(0, key); off(3, key); off(4, key);
            down.reset(k);
            bool low = false, high = false;
            for (int i = 0; i < 128; ++i) if (down[i]) (i < split ? low : high) = true;
            if (!low) { if (!pedal) quiet(0); if (k < split) for (int i = 0; i < split; ++i) vmidi[1].addEvent(MidiMessage::noteOff(1, i), 0); }
            if (!high && !pedal) { quiet(2); if (acmp || !low) quiet(1); }
            sent[k] = -1;
            if (held.contains(k)) {
                held.removeFirstMatchingValue(k);
                if (held.isEmpty() && syncStop && playing) { stop(); syncStart = true; }
            }
        } else {
            for (int p = 0; p < 3; ++p) {
                if (m.isController() && learning[p]) { exprCC[p] = m.getControllerNumber(); learning[p] = false; }
                if (m.isController() && m.getControllerNumber() == exprCC[p]) exprVal[p] = m.getControllerValue(), moved[p] = moved[p] || m.getControllerValue() > 10, vmidi[p].addEvent(MidiMessage::controllerEvent(1, 11, m.getControllerValue()), 0);
                else if (!(trillBank && p != 0 && m.isControllerOfType(1))) { auto c = m; c.setChannel(1); vmidi[p].addEvent(c, 0); }
            }
            if (m.isPitchWheel()) { bend[17] = m.getPitchWheelValue(); applyPitch(17, 0); }
            else if (m.isController() && m.getControllerNumber() == 1) { trillAmt = m.getControllerValue(); mod[17] = trillBank ? 0 : trillAmt; applyPitch(17, 0); }
            else if (m.isController()) for (int ch : { 0, 3, 4 }) if (auto* f = synth(ch)) tsf_channel_midi_control(f, ch, m.getControllerNumber(), m.getControllerValue());
            // pedal dilepas dan tidak ada tuts ditekan: pastikan VST benar-benar diam
            if (m.isController() && m.getControllerNumber() == 64 && !pedal && down.none()) for (int p = 0; p < 3; ++p) quiet(p);
        }
    }
    bool match(int mask) {
        const int shapes[] = { 0x091, 0x089, 0x491, 0x489, 0x891 };  // maj min 7 m7 maj7
        for (int t = 0; t < 5; ++t)
            for (int r = 0; r < 12; ++r)
                if ((((shapes[t] << r) | (shapes[t] >> (12 - r))) & 0xfff) == mask) { root = r; type = t; return true; }
        return false;
    }
    void detect() {
        const int mode = fingering;
        if (held.isEmpty() || (mode == 0 && held.size() < 3) || (mode == 2 && held.size() < 2)) return;
        int mask = 0, low = 127, high = 0;
        for (int k : held) { mask |= 1 << (k % 12); low = jmin(low, k); high = jmax(high, k); }
        bool found = held.size() >= 3 && match(mask);
        int slash = -1;
        // dua tuts: jarak 4 = mayor (C+E), jarak 3 = minor (C+D#); nada bawah = root
        auto pair = [this](int a, int b) {
            const int gap = (b - a) % 12;
            if (gap != 3 && gap != 4) return false;
            root = a % 12; type = gap == 3 ? 1 : 0; return true;
        };
        if (mode == 1 && held.size() == 2) found = pair(low, high);
        if (mode == 2) {   // nada terendah menjadi bass
            int upper = 0, next = 127;
            for (int k : held) if (k != low) { upper |= 1 << (k % 12); next = jmin(next, k); }
            if (!found && held.size() >= 4) found = match(upper);          // mis. D + C-E-G = C/D
            if (!found && held.size() == 3) found = pair(next, high);      // mis. D + C-E = C/D
            if (!found && held.size() == 2) {
                if (!pair(low, high)) { root = high % 12; type = 0; }      // mis. E + C = C/E
                found = true;
            }
            if (found) slash = low % 12;
        }
        if (!found && mode == 1 && held.size() <= 3) {   // satu jari: nada tertinggi = root
            bool white = false, black = false;
            for (int k : held) if (k != high) (MidiMessage::isMidiNoteBlack(k) ? black : white) = true;
            root = high % 12; type = black && white ? 3 : black ? 1 : white ? 2 : 0; found = true;
        }
        if (!found) return;
        bassNote = slash;
        if (syncStart && !playing) start();
    }
    void tick() {
        if (external) { release(); wait += rate * 15.0 / tempo; return; }
        if (step < 16 && step % 4 == 0 && pending >= 0) { section = pending.exchange(-1); if (section == Intro || section == Ending) step = 0; }
        if (step == 16) {
            step = 0;
            const int next = pending.exchange(-1);
            if (section == Ending) { stop(); return; }
            if (next >= 0) section = next;
            else if (section == Intro || section == Fill) section = MainA;
        }
        const int sec = section, v = sec == MainB ? 1 : 0;
        for (int r = 0; r < 3; ++r) {
            const bool fillHit = sec == Fill && r == 1 && step >= 8;
            if (fillHit || (drum[v][r][step] && !(sec == Intro && r == 1))) note(9, drumNotes[r], r == 2 ? 0.5f : 0.9f);
        }
        if (acmp && step % 4 == 0) {
            release();
            const int third = (type == 1 || type == 3) ? 3 : 4;
            const int on2 = bassNote; const bool slash = on2 >= 0 && on2 != root;
            const int pc = ((slash ? on2 : root.load()) + trans + 12) % 12;
            bass = 36 + (pc > 8 ? pc - 12 : pc) + (slash || step % 8 == 0 ? 0 : 7);
            note(1, bass, 0.85f);
            for (int i : { 0, third, 7, type == 4 ? 11 : (type >= 2 ? 10 : 12) }) {
                chordOn.add(55 + (root + i + 5 + trans + 12) % 12);
                note(2, chordOn.getLast(), 0.5f);
            }
        }
        pos16 = step;
        ++step;
        wait += rate * 15.0 / tempo;
    }
};

struct Skin { uint32 bg, panel, top, bottom, down, text, ink, mark, track; };
static const Skin skins[] = {
    { 0xff060d1a, 0xff0c1a30, 0xff25456e, 0xff122743, 0xff0d1c33, 0xfff2f2f2, 0xfff2f2f2, 0xffc4ccd8, 0xff34465f },   // biru tua
    { 0xff000000, 0xff000000, 0xff2a2a2a, 0xff0c0c0c, 0xff000000, 0xfff2f2f2, 0xfff2f2f2, 0xffbdbdbd, 0xff3a3a3a } }; // hitam pekat
static int skinNo = 0;
static const Skin& skin() { return skins[skinNo]; }

struct Silver : LookAndFeel_V4 {
    void drawButtonBackground(Graphics& g, Button& b, const Colour&, bool, bool down) override {
        auto r = b.getLocalBounds().toFloat().reduced(1.5f);
        const Skin& k = b.getProperties().contains("skin") ? skins[(int) b.getProperties()["skin"]] : skin();
        g.setGradientFill(ColourGradient(Colour(down ? k.down : k.top), 0, 0, Colour(k.bottom), 0, r.getBottom(), false));
        g.fillRoundedRectangle(r, 5);
        if (b.getProperties().contains("lamp")) { g.setColour(b.getToggleState() ? Colour(0xff1470ff) : Colour(0xffe01818)); g.fillEllipse(8, r.getCentreY() - 4.5f, 9, 9); }
        g.setColour(Colour(b.getToggleState() ? 0xff1e88ff : 0xff6e6e6e));
        g.drawRoundedRectangle(r, 5, b.getToggleState() ? 1.2f : 1.0f);
    }
    void drawButtonText(Graphics& g, TextButton& b, bool, bool) override {
        g.setColour(Colour(b.getProperties().contains("skin") ? skins[(int) b.getProperties()["skin"]].text : skin().text)); g.setFont(FontOptions(b.getProperties().contains("fs") ? (float) b.getProperties()["fs"] : b.getProperties().contains("small") ? 11.0f : b.getProperties().contains("lamp") ? 14.0f : 17.0f));
        g.drawFittedText(b.getButtonText(), b.getLocalBounds().reduced(b.getProperties().contains("small") ? 1 : 3), Justification::centred, 2);
    }
    void drawLinearSlider(Graphics& g, int x, int y, int w, int h, float pos, float lo, float hi,
                          const Slider::SliderStyle st, Slider& s) override {
        if (s.getProperties().contains("scroll")) {   // slider geser tipis mixer
            const float tw = w * 0.5f, tx = x + (float) (s.valueToProportionOfLength(s.getValue()) * (w - tw));
            g.setColour(Colours::black.withAlpha(0.35f)); g.fillRoundedRectangle((float) x, y + h * 0.5f - 1, (float) w, 2.0f, 1.0f);
            g.setColour(Colour(0xff1e88ff)); g.fillRoundedRectangle(tx, y + h * 0.5f - 1.5f, tw, 3.0f, 1.5f);
            return;
        }
        if (!s.isVertical()) { LookAndFeel_V4::drawLinearSlider(g, x, y, w, h, pos, lo, hi, st, s); return; }
        const float cx = x + w * 0.42f, capW = jmin(32.0f, w * 0.5f), capH = jmin(46.0f, h * 0.3f);
        g.setColour(Colour(skin().mark)); g.setFont(Font(FontOptions(12.0f)));
        for (int v : { 10, 5, 0, -5, -10, -20, -26 }) {
            const float ty = s.getPositionOfValue(v), th = v == 0 ? 2.0f : 1.0f;
            g.fillRect(cx - capW * 0.5f, ty - th / 2, capW * 0.36f, th); g.fillRect(cx + capW * 0.14f, ty - th / 2, capW * 0.36f, th);
            g.drawText(v == -26 ? String::fromUTF8("\xe2\x88\x9e") : String(std::abs(v)), (int) (cx + capW * 0.5f) + 3, (int) ty - 7, 22, 14, Justification::left);
        }
        for (float dy = s.getPositionOfValue(5) + 5; dy < s.getPositionOfValue(-5) - 4; dy += 6)
            for (float dx = 0; dx < capW * 0.34f; dx += 8) { const float o = (int) (dy / 6) % 2 ? 4.0f : 0.0f; g.fillRect(cx - capW * 0.5f + dx + o, dy, 1.5f, 1.5f); g.fillRect(cx + capW * 0.16f + dx + o, dy, 1.5f, 1.5f); }
        g.setColour(Colour(skin().track)); g.fillRoundedRectangle(cx - 2.5f, y - 8.0f, 5.0f, h + 16.0f, 2.5f);
        const Rectangle<float> cap(cx - capW / 2, pos - capH / 2, capW, capH);
        g.setColour(Colours::black.withAlpha(0.3f)); g.fillRoundedRectangle(cap.translated(5, 4), 4);
        ColourGradient grad(Colour(0xff999999), 0, cap.getY(), Colour(0xff222222), 0, cap.getBottom(), false);
        grad.addColour(0.18, Colour(0xff111111)); grad.addColour(0.5, Colour(0xff555555)); grad.addColour(0.8, Colour(0xff999999)); grad.addColour(0.86, Colour(0xff050505));
        g.setGradientFill(grad); g.fillRoundedRectangle(cap, 4);
        g.setColour(Colours::black); for (float k : { 0.18f, 0.3f, 0.68f }) g.fillRect(cap.getX(), cap.getY() + capH * k, capW, 1.5f);
        g.setColour(Colour(0xffdddddd)); g.fillRect(cap.getX(), pos - 1.5f, capW, 3.0f);
        g.setColour(Colour(skin().mark).withAlpha(0.6f)); g.drawRoundedRectangle(cap, 4, 1.0f);
    }
};

struct SplitKeys : MidiKeyboardComponent {
    Engine& e;
    SplitKeys(Engine& en) : MidiKeyboardComponent(en.keys, horizontalKeyboard), e(en) {}
    void paintOverChildren(Graphics& g) override {
        g.setColour(Colours::red); g.fillRect(getRectangleForKey(e.split).getX() - 2.0f, 0.0f, 4.0f, (float) getHeight());
    }
    void moveSplit(float x) {
        int best = 36; for (int n = 37; n <= 84; ++n) if (std::abs(getRectangleForKey(n).getX() - x) < std::abs(getRectangleForKey(best).getX() - x)) best = n;
        e.split = best; repaint();
    }
    // klik kanan pada tuts = pindahkan split point
    bool mouseDownOnKey(int n, const MouseEvent& ev) override { if (!ev.mods.isPopupMenu()) return true; e.split = jlimit(36, 84, n); repaint(); return false; }
    bool mouseDraggedToKey(int, const MouseEvent& ev) override { return !ev.mods.isPopupMenu(); }
};

// kotak merah kecil di atas tuts
struct SplitHandle : Component {
    SplitKeys& k;
    SplitHandle(SplitKeys& keys) : k(keys) {}
    float at() const { return k.getRectangleForKey(k.e.split).getX(); }
    bool hitTest(int x, int) override { return std::abs(x - at()) <= 9.0f; }
    void paint(Graphics& g) override {
        const float x = at();
        g.setColour(Colours::red); g.fillRect(x - 5.0f, 4.0f, 10.0f, 10.0f); g.fillRect(x - 1.0f, 14.0f, 2.0f, getHeight() - 14.0f);
        g.setColour(Colours::white); g.drawRect(x - 5.0f, 4.0f, 10.0f, 10.0f, 1.0f);
    }
    void mouseDrag(const MouseEvent& ev) override { k.moveSplit(ev.position.x); repaint(); }
};

struct Chip : TextButton {
    std::function<void(juce::Point<int>)> dropped, moving;
    void mouseDrag(const MouseEvent& ev) override { TextButton::mouseDrag(ev); if (moving && !ev.mods.isPopupMenu()) moving(ev.getScreenPosition()); }
    std::function<void()> right;
    void mouseDown(const MouseEvent& ev) override { if (ev.mods.isPopupMenu()) { if (right) right(); } else TextButton::mouseDown(ev); }
    void mouseUp(const MouseEvent& ev) override { if (ev.mods.isPopupMenu()) return; TextButton::mouseUp(ev); if (ev.mouseWasDraggedSinceMouseDown() && dropped) dropped(ev.getScreenPosition()); }
};

struct Wiring : Component {
    std::atomic<int>* wire; String name; juce::Point<float> drag; int held = -1;
    Wiring(std::atomic<int>* w, String n) : wire(w), name(n) {}
    juce::Point<float> from(int c) const { return { 150.0f, 50.0f + c * 50.0f }; }
    juce::Point<float> jack(int i) const { return { getWidth() - 100.0f, 20.0f + i * 36.0f }; }
    void paint(Graphics& g) override {
        g.fillAll(Colour(0xff202020)); g.setColour(Colours::white);
        g.drawFittedText(name, 6, 40, 110, 70, Justification::centred, 3); g.drawRoundedRectangle(6, 25, 150, 100, 6, 2);
        for (int i = 0; i < 4; ++i) { g.setColour(Colours::silver); g.fillEllipse(Rectangle<float>(18, 18).withCentre(jack(i))); g.drawText("OUT " + String(i + 1), getWidth() - 84, (int) jack(i).y - 10, 80, 20, Justification::left); }
        for (int c = 0; c < 2; ++c) {
            const auto a = from(c); const int w = wire[c];
            const auto b = held == c ? drag : w >= 0 ? jack(w) : a.translated(50, 30);
            Path p; p.startNewSubPath(a); p.cubicTo(a.x + 80, a.y + 40, b.x - 80, b.y + 40, b.x, b.y);
            g.setColour(c == 0 ? Colours::white : Colours::red); g.strokePath(p, PathStrokeType(6));
            g.fillEllipse(Rectangle<float>(14, 14).withCentre(a)); g.fillEllipse(Rectangle<float>(14, 14).withCentre(b));
            g.drawText(c == 0 ? "L" : "R", (int) a.x - 28, (int) a.y - 10, 18, 20, Justification::centred);
        }
    }
    void mouseDown(const MouseEvent& ev) override {
        held = -1;
        for (int c = 0; c < 2; ++c) if (ev.position.getDistanceFrom(from(c)) < 22 || (wire[c] >= 0 && ev.position.getDistanceFrom(jack(wire[c])) < 14)) held = c;
        drag = ev.position;
    }
    void mouseDrag(const MouseEvent& ev) override { drag = ev.position; repaint(); }
    void mouseUp(const MouseEvent& ev) override {
        if (held < 0 || !ev.mouseWasDraggedSinceMouseDown()) { held = -1; return; }
        wire[held] = -1;
        for (int i = 0; i < 4; ++i) if (ev.position.getDistanceFrom(jack(i)) < 18) wire[held] = i;
        held = -1; repaint();
    }
};

#if JUCE_WINDOWS && JUCE_64BIT
extern "C" __declspec(dllimport) long long __stdcall SetWindowLongPtrW(void*, int, long long);
#endif
// Jadikan jendela VST "milik" jendela utama: selalu di depannya, menu plugin tetap bisa muncul
static void stayAbove(Component& window, Component& owner) {
   #if JUCE_WINDOWS && JUCE_64BIT
    auto* w = window.getPeer(); auto* o = owner.getTopLevelComponent()->getPeer();
    if (w && o) SetWindowLongPtrW(w->getNativeHandle(), -8 /* GWLP_HWNDPARENT */, (long long) o->getNativeHandle());
   #else
    ignoreUnused(owner); window.setAlwaysOnTop(true);
   #endif
}

struct PluginWindow : DocumentWindow {
    TextButton save { "SAVE" }, learn;
    struct Body : Component {
        std::unique_ptr<AudioProcessorEditor> ed; TextButton &b, &l; Wiring wiring;
        std::atomic<float>* amt; Slider knob[2], level; Label cap[2], levelCap;
        void sync() { if (amt && !level.isMouseButtonDown()) level.setValue(amt[2].load(), dontSendNotification); if (amt) for (int i = 0; i < 2; ++i) if (!knob[i].isMouseButtonDown()) knob[i].setValue(amt[i] * 100.0f, dontSendNotification); }
        Body(AudioProcessorEditor* a, TextButton& s, TextButton& t, std::atomic<int>* w, String n, bool swam, std::atomic<float>* f) : ed(a), b(s), l(t), wiring(w, n), amt(f) {
            if (amt) for (int i = 0; i < 2; ++i) {
                knob[i].setSliderStyle(Slider::RotaryHorizontalVerticalDrag); knob[i].setRange(0, 100, 1); knob[i].setTextBoxStyle(Slider::TextBoxRight, false, 46, 22);
                knob[i].onValueChange = [this, i] { amt[i] = (float) knob[i].getValue() / 100.0f; };
                cap[i].setText(i == 0 ? "REVERB" : "DELAY", dontSendNotification); addAndMakeVisible(knob[i]); addAndMakeVisible(cap[i]); }
            if (amt) {
                level.setSliderStyle(Slider::RotaryHorizontalVerticalDrag); level.setRange(-26, 12, 1); level.setTextBoxStyle(Slider::TextBoxRight, false, 46, 22); level.setTextValueSuffix(" dB");
                level.onValueChange = [this] { amt[2] = (float) level.getValue(); };
                levelCap.setText("LEVEL", dontSendNotification); addAndMakeVisible(level); addAndMakeVisible(levelCap); }
            sync();
            addAndMakeVisible(*ed); addAndMakeVisible(b); addChildComponent(l); l.setVisible(swam); addAndMakeVisible(wiring); fit(); }
        void fit() { const bool bare = !b.isVisible(); wiring.setVisible(!bare);   // bare = jendela VST track
            const int fxH = amt && !bare ? 70 : 0;
            for (int i = 0; i < 2; ++i) { knob[i].setVisible(fxH > 0); cap[i].setVisible(fxH > 0); }
            level.setVisible(fxH > 0); levelCap.setVisible(fxH > 0);
            setSize(jmax(640, ed->getWidth()), ed->getHeight() + (bare ? 0 : 186) + fxH);
            levelCap.setBounds(430, getHeight() - 215, 70, 60); level.setBounds(500, getHeight() - 215, 120, 60);
            for (int i = 0; i < 2; ++i) { cap[i].setBounds(10 + i * 210, getHeight() - 215, 70, 60); knob[i].setBounds(80 + i * 210, getHeight() - 215, 120, 60); } b.setBounds(0, 0, 110, 34); l.setBounds(114, 0, getWidth() - 114, 34);
            ed->setTopLeftPosition(0, bare ? 0 : 36); wiring.setBounds(0, getHeight() - 150, getWidth(), 150); }
        void childBoundsChanged(Component* c) override { if (c == ed.get()) fit(); }
    };
    Body* body = nullptr;
    PluginWindow(AudioPluginInstance& p, std::atomic<int>* wire, std::atomic<float>* amt = nullptr) : DocumentWindow(p.getName(), Colours::darkgrey, closeButton) {
        setUsingNativeTitleBar(true);
        AudioProcessorEditor* ed = p.hasEditor() ? p.createEditorIfNeeded() : nullptr;
        if (ed == nullptr) ed = new GenericAudioProcessorEditor(p);
        body = new Body(ed, save, learn, wire, p.getName(), p.getName().containsIgnoreCase("SWAM"), amt);
        setContentOwned(body, true);
        centreWithSize(getWidth(), getHeight()); setVisible(true);
    }
    void closeButtonPressed() override {
        for (int i = TopLevelWindow::getNumTopLevelWindows(); --i >= 0;)   // aktifkan jendela utama dulu
            if (auto* w = TopLevelWindow::getTopLevelWindow(i)) if (w->getName() == "V Arranger") w->toFront(true);
        setVisible(false);
    }
};

struct StyleButton : TextButton {
    std::function<void()> edit; String item = "Edit Style"; std::function<void(PopupMenu&)> extra;
    using TextButton::TextButton;
    void mouseDown(const MouseEvent& ev) override {
        if (!ev.mods.isPopupMenu()) { TextButton::mouseDown(ev); return; }
        PopupMenu m; m.addItem(item, edit); if (extra) extra(m); m.showMenuAsync({});
    }
    void mouseUp(const MouseEvent& ev) override { if (!ev.mods.isPopupMenu()) TextButton::mouseUp(ev); }
};

struct IconButton : TextButton {
    int icon;   // 0 = sebelumnya, 1 = berikutnya, 2 = disket
    IconButton(int i) : icon(i) {}
    void paintButton(Graphics& g, bool over, bool down) override {
        getLookAndFeel().drawButtonBackground(g, *this, Colours::grey, over, down);
        const auto a = getLocalBounds().toFloat().withSizeKeepingCentre(18.0f, 18.0f);
        g.setColour(Colour(skin().text));
        Path p;
        if (icon == 0) p.addTriangle(a.getRight(), a.getY(), a.getRight(), a.getBottom(), a.getX(), a.getCentreY());
        if (icon == 1) p.addTriangle(a.getX(), a.getY(), a.getX(), a.getBottom(), a.getRight(), a.getCentreY());
        if (icon < 2) { g.fillPath(p); return; }
        p.startNewSubPath(a.getTopLeft()); p.lineTo(a.getRight() - 4, a.getY()); p.lineTo(a.getRight(), a.getY() + 4);
        p.lineTo(a.getBottomRight()); p.lineTo(a.getBottomLeft()); p.closeSubPath();
        g.fillPath(p);
        g.setColour(Colour(skin().bottom)); g.fillRect(a.getX() + 4, a.getY() + 10, 10.0f, 8.0f);
        g.fillRect(a.getX() + 4, a.getY(), 9.0f, 6.0f);
        g.setColour(Colour(skin().text)); g.fillRect(a.getX() + 9, a.getY() + 1, 2.5f, 4.0f);
    }
};

// Tombol STYLE ELEMENT: label di atas, lampu LED di bawah
struct LampButton : TextButton {
    Colour lamp, lit;
    int blink = 0;   // 0 = tidak berkedip, 1 = kedip menyala, 2 = kedip padam
    LampButton(const String& t, Colour off, Colour on) : TextButton(t), lamp(off), lit(on) {}
    void paintButton(Graphics& g, bool over, bool down) override {
        const bool active = blink == 1 || (blink == 0 && (getToggleState() || down));
        const float w = (float) getWidth(), h = (float) getHeight();
        g.setColour(Colours::white.withAlpha(over ? 1.0f : 0.85f)); g.setFont(FontOptions(14.0f, Font::bold));
        g.drawText(getButtonText(), 0, 0, getWidth(), 20, Justification::centred);
        const Rectangle<float> box(3.0f, 24.0f, w - 6.0f, h - 25.0f);
        g.setGradientFill(ColourGradient(Colour(0xff4a5064), 0, box.getY(), Colour(0xff1a1d27), 0, box.getBottom(), false));
        g.fillRoundedRectangle(box, 5.0f);
        g.setColour(Colour(0xff0c0e14)); g.drawRoundedRectangle(box, 5.0f, 1.5f);
        const Colour c = active ? lit : lamp.darker(blink == 2 ? 0.9f : 0.2f);   // saat kedip, fase padam dibuat gelap
        const Rectangle<float> led(box.getX() + 15.0f, box.getY() + 6.0f, box.getWidth() - 30.0f, 4.0f);
        g.setColour(c.withAlpha(active ? 0.45f : 0.15f)); g.fillRoundedRectangle(led.expanded(2.0f), 4.0f);
        g.setColour(c); g.fillRoundedRectangle(led, 2.0f);
        g.setColour(Colours::white.withAlpha(active ? 0.45f : 0.15f)); g.fillRoundedRectangle(led.reduced(4.0f, 1.2f), 0.8f);
    }
};

struct Sheet : Component { void paint(Graphics& g) override { g.fillAll(Colour(0xff303030)); } };

struct LearnBox : Component {
    String title;
    void paint(Graphics& g) override {
        g.setColour(Colour(skin().panel)); g.fillRoundedRectangle(getLocalBounds().toFloat(), 8);
        g.setColour(Colour(0xff1e88ff)); g.drawRoundedRectangle(getLocalBounds().toFloat().reduced(1), 8, 1.0f);
        g.setColour(Colour(skin().ink)); g.setFont(FontOptions(18.0f, Font::bold));
        g.drawText(title, 14, 8, getWidth() - 300, 34, Justification::left);
    }
};

struct PopPanel : Component {
    String title; StringArray marks;
    void paint(Graphics& g) override {
        g.setColour(Colour(skin().panel)); g.fillRoundedRectangle(getLocalBounds().toFloat(), 8);
        g.setColour(Colour(0xff1e88ff)); g.drawRoundedRectangle(getLocalBounds().toFloat().reduced(1), 8, 1.0f);
        g.setColour(Colour(skin().ink)); g.setFont(FontOptions(15.0f, Font::bold));
        g.drawText(title, 0, 4, getWidth(), 18, Justification::centred);
        for (int i = 0; i < marks.size(); ++i) g.drawText(marks[i], 8 + i * 66, 24, 66, 16, Justification::centred);
    }
};

// ===================== STYLE CREATOR (lembar 2) =====================
struct CNote { int track, key; double start, len; bool sel; int vel = 100; };
struct CEvent { int track, type; double start; int val; };
struct CSection { double bars = 1.0; int midiPlus = 0, dest = 0; std::vector<CNote> notes; bool onBar = false; std::vector<CEvent> events; std::map<int, std::array<double, 4>> fade; };  // fade per track: in0, in1, out0, out1 (ketukan)  // dest: 0 none, 1 previous, 2+n section n
// item menu dengan kotak centang putih kecil
struct CheckItem : PopupMenu::CustomComponent {
    String text; bool on;
    CheckItem(String t, bool o) : text(t), on(o) {}
    void getIdealSize(int& w, int& h) override { w = 150; h = 26; }
    void paint(Graphics& g) override {
        if (isItemHighlighted()) g.fillAll(Colour(0xff1e88ff));
        g.setColour(Colours::white); g.fillRect(8, 6, 14, 14);
        g.setFont(FontOptions(15.0f)); g.drawText(text, 32, 0, getWidth() - 34, getHeight(), Justification::centredLeft);
        if (on) { g.setColour(Colours::black); g.drawLine(10.0f, 13.0f, 14.0f, 17.0f, 2.5f); g.drawLine(14.0f, 17.0f, 20.0f, 9.0f, 2.5f); }
    }
};
struct CStrip : Component {
    Label name; ComboBox inst, cta; TextButton efx { "ADD EFX" }, solo { "S" }, mute { "M" }; Slider vol { Slider::LinearHorizontal, Slider::NoTextBox }; Label db; Slider revK { Slider::RotaryHorizontalVerticalDrag, Slider::NoTextBox }, dlyK { Slider::RotaryHorizontalVerticalDrag, Slider::NoTextBox };
    TextButton drumB { "EDIT DRUM" }; bool isDrum = false;
    void setDrumMode(bool d) { isDrum = d; drumB.setVisible(d); dlyK.setVisible(!d); repaint(); }
    void paint(Graphics& g) override {
        g.fillAll(Colour(0xff111111)); g.setColour(Colours::white); g.setFont(FontOptions(12.0f));
        g.drawText("REV " + String((int) revK.getValue()), 4, 114, 60, 34, Justification::left);
        if (!isDrum) g.drawText("DLY " + String((int) dlyK.getValue()), 108, 114, 60, 34, Justification::left);
    }
    void resized() override {
        const int w = getWidth() - 4;
        name.setBounds(2, 2, w, 20); inst.setBounds(2, 24, w, 20); cta.setBounds(2, 46, w, 20);
        solo.setBounds(2, 68, 24, 20); mute.setBounds(28, 68, 24, 20); db.setBounds(54, 68, w - 52, 20);
        efx.setBounds(2, 90, w, 20); revK.setBounds(62, 113, 36, 36); dlyK.setBounds(166, 113, 36, 36); drumB.setBounds(106, 118, getWidth() - 108, 26);
    }
};
// lembar EDIT DRUM: satu kolom per bagian, berderet ke kanan
struct DrumSheet : Component {
    struct Column : Component {
        TextButton name; Slider s[5]; bool tone = true;
        void paint(Graphics& g) override {
            g.setColour(Colour(0xff111111)); g.fillRoundedRectangle(getLocalBounds().toFloat().reduced(2.0f), 5.0f);
            g.setColour(Colours::white); g.setFont(FontOptions(12.0f));
            const char* label[] = { "LOW", "MID", "HIGH", "PANJANG", "VOLUME" };
            for (int i = 0; i < 5; ++i) if (s[i].isVisible()) g.drawText(label[i], 0, 40 + i * 84, getWidth(), 14, Justification::centred);
        }
        void resized() override {
            name.setBounds(4, 6, getWidth() - 8, 28);
            for (int i = 0; i < 5; ++i) s[i].setBounds(4, 54 + i * 84, getWidth() - 8, 68);
        }
    };
    OwnedArray<Column> cols; Label title; TextButton close { "TUTUP" }, reset { "RESET" };
    DrumSet* set = nullptr; bool filling = false;
    std::function<void(int)> changed, audition;
    DrumSheet() {
        addAndMakeVisible(title); addAndMakeVisible(close); addAndMakeVisible(reset);
        close.onClick = [this] { setVisible(false); };
        reset.onClick = [this] { if (!set) return; for (int i = 0; i <= drumPieces; ++i) { set[i] = {}; if (changed) changed(i); } load(); };
        for (int c = 0; c <= drumPieces; ++c) {
            auto* col = cols.add(new Column()); addAndMakeVisible(col); col->addAndMakeVisible(col->name);
            col->name.setButtonText(c < drumPieces ? pieceNames[c] : "SEMUA (VST)");
            col->name.onClick = [this, c] { if (c < drumPieces && audition) audition(pieceKeys[c]); };
            for (int i = 0; i < 5; ++i) {
                auto& k = col->s[i]; col->addAndMakeVisible(k);
                k.setSliderStyle(Slider::RotaryHorizontalVerticalDrag); k.setTextBoxStyle(Slider::TextBoxBelow, false, 84, 18); k.setWantsKeyboardFocus(false);
                if (i < 3) { k.setRange(-12, 12, 1); k.setDoubleClickReturnValue(true, 0); }
                else if (i == 3) { k.setRange(0.05, 8.0, 0.05); k.setSkewFactorFromMidPoint(1.0); k.setDoubleClickReturnValue(true, 8.0);
                    k.textFromValueFunction = [](double v) { return v >= 8.0 ? String("Asli") : String(v, 2) + " s"; }; }
                else { k.setRange(-24, 6, 1); k.setDoubleClickReturnValue(true, 0); }
                k.onValueChange = [this, c] { store(c); };
            }
        }
    }
    void store(int c) {
        if (filling || !set) return;
        auto& k = cols[c]->s; const double len = k[3].getValue();
        set[c] = { (float) k[4].getValue(), (float) k[0].getValue(), (float) k[1].getValue(), (float) k[2].getValue(), len >= 8.0 ? 0.0f : (float) len };
        if (changed) changed(c);
    }
    void load() {
        filling = true;
        for (int c = 0; c <= drumPieces; ++c) {
            const auto& d = set[c]; auto& k = cols[c]->s;
            k[0].setValue(d.low); k[1].setValue(d.mid); k[2].setValue(d.high); k[3].setValue(d.len > 0 ? d.len : 8.0); k[4].setValue(d.vol); k[3].updateText();
        }
        filling = false;
    }
    void open(DrumSet* values, const String& track, bool vst) {
        set = values; load();
        title.setText("EDIT DRUM - " + track + (vst ? "   (VST: per bagian hanya VOLUME; LOW/MID/HIGH di kolom SEMUA)" : "   (klik nama bagian untuk tes bunyi)"), dontSendNotification);
        for (int c = 0; c < drumPieces; ++c) for (int i = 0; i < 4; ++i) cols[c]->s[i].setVisible(!vst);
        cols[drumPieces]->setVisible(vst); cols[drumPieces]->s[3].setVisible(false); cols[drumPieces]->s[4].setVisible(false);
        setVisible(true); toFront(false); repaint();
    }
    void paint(Graphics& g) override { g.fillAll(Colour(0xf0333849)); }
    void resized() override {
        title.setBounds(10, 6, getWidth() - 240, 28); reset.setBounds(getWidth() - 220, 6, 100, 28); close.setBounds(getWidth() - 110, 6, 100, 28);
        const int w = (getWidth() - 8) / (drumPieces + 1);
        for (int c = 0; c <= drumPieces; ++c) cols[c]->setBounds(4 + c * w, 40, w, getHeight() - 44);
    }
};
struct StyleCreator : Component, private Timer, private MidiKeyboardState::Listener {
    static constexpr int numSec = 25, numPads = 4, numAll = numSec + numPads, maxTracks = 16, padBase = 18, slots = 22;
    OwnedArray<CStrip> padStrips; int lastTrack = 0; String lastPads;
    CStrip* strip(int i) const { return i >= padBase ? padStrips[i - padBase] : strips[i]; }
    int rowH = 12;   // tinggi baris not, diubah dengan CTRL + gulir
    struct Grid : Component, FileDragAndDropTarget {
        StyleCreator& o; Point<int> from; Rectangle<int> band; int drawing = -1, hit = -1; bool right = false, shifted = false; int resizing = 0; bool adding = false; std::vector<bool> kept; struct Moving { int s, i; CNote was; }; std::vector<Moving> moving;
        Grid(StyleCreator& s) : o(s) {}
        const int& rowH = o.rowH;
        void mouseWheelMove(const MouseEvent& ev, const MouseWheelDetails& w) override {
            const auto local = ev.getEventRelativeTo(&o.view);
            const float d = std::abs(w.deltaY) > 0.0f ? w.deltaY : w.deltaX;
            if (ev.mods.isCtrlDown() && ev.mods.isShiftDown()) { if (d != 0.0f) o.zoomTime(o.ppb * (d > 0 ? 1.2 : 1.0 / 1.2), local.x); }   // zoom kiri-kanan
            else if (ev.mods.isCtrlDown()) o.zoomRows(w.deltaY, local.y);
            else Component::mouseWheelMove(ev, w);
        }
        bool isInterestedInFileDrag(const StringArray& files) override { return files.size() > 0 && File(files[0]).hasFileExtension("mid;midi"); }
        void filesDropped(const StringArray& files, int x, int) override { if (o.cur < numSec) o.focus(o.secAt(x / o.ppb)); o.importMidi(File(files[0]), jmax(0.0, std::floor(o.localBeat(x) / o.snapLen()) * o.snapLen())); }
        Rectangle<int> rect(const CNote& n, int s) const { return { (int) ((o.secStart(s) + n.start) * o.ppb), (127 - n.key) * rowH, jmax(4, (int) (n.len * o.ppb)), rowH - 1 }; }
        void paint(Graphics& g) override {
            for (int k = 0; k < 128; ++k) {
                g.setColour(Colour(MidiMessage::isMidiNoteBlack(k) ? 0xff23262f : 0xff2d313c)); g.fillRect(0, (127 - k) * rowH, getWidth(), rowH - 1);
                if (k % 12 == 0) { g.setColour(Colours::grey); g.setFont(FontOptions(11.0f)); g.drawText("C" + String(k / 12 - 1), 3, (127 - k) * rowH, 30, rowH, Justification::left); }
            }
            const double barLen = o.barLen(); double step = o.snapLen();
            while (step * o.ppb < 5) step *= 2;
            const auto clip = g.getClipBounds();
            const bool pad = o.cur >= numSec;
            for (int s = pad ? o.cur : 0; s <= (pad ? o.cur : numSec - 1); ++s) {
                const double start = o.secStart(s), len = o.barsAll(s) * barLen;
                const int x = (int) (start * o.ppb), end = (int) ((start + len) * o.ppb), gap = (int) (barLen * o.ppb);
                if (x > clip.getRight()) break;
                if (end + gap < clip.getX()) continue;
                if (!pad && o.secs[s].midiPlus > 0) { g.setColour(Colours::yellow.withAlpha(0.12f)); g.fillRect((int) ((start + o.secs[s].bars * barLen) * o.ppb), 0, (int) (o.secs[s].midiPlus * barLen * o.ppb), getHeight()); }
                const double from = std::floor(jmax(0.0, clip.getX() / o.ppb - start) / step) * step;
                for (double b = from; b < len && (start + b) * o.ppb < clip.getRight(); b += step) {
                    const bool bar = std::fmod(b, barLen) < 0.01;
                    g.setColour(Colours::white.withAlpha(bar ? 0.6f : std::fmod(b, 1.0) < 0.01 ? 0.42f : 0.2f));
                    g.fillRect((int) ((start + b) * o.ppb), 0, bar ? 2 : 1, getHeight());
                }
                if (!pad) { g.setColour(Colours::black.withAlpha(0.45f)); g.fillRect(end, 0, gap, getHeight()); }   // jeda antar section
                for (auto& n : o.secs[s].notes) {
                    if (n.track != o.track || n.start >= len) continue;   // hanya not track yang dipilih
                    const float light = 0.45f + 0.55f * n.vel / 127.0f;   // makin pelan makin gelap
                    g.setColour((n.sel ? Colours::orange : Colour(0xff4cc9ff)).withMultipliedBrightness(light)); g.fillRect(rect(n, s));
                }
            }
            g.setColour(Colours::white.withAlpha(0.2f)); g.fillRect(band);
            for (int i = 0; i < numSec && !pad; ++i) for (int d = 0; d < 2; ++d) {
                const auto it = o.secs[i].fade.find(o.track); if (it == o.secs[i].fade.end()) continue;
                const double a = it->second[d * 2], b = it->second[d * 2 + 1];
                if (b <= a) continue;
                const double st = o.secStart(i), x0 = (st + std::floor(a / barLen) * barLen) * o.ppb, x1 = (st + std::ceil(b / barLen - 0.001) * barLen) * o.ppb;
                g.setColour(Colour(0xff2f8cff).withAlpha(0.18f)); g.fillRect((float) x0, 0.0f, (float) (x1 - x0), (float) getHeight());
                const float top = (float) o.view.getViewPositionY() + 16.0f, low = top + (float) o.view.getHeight() - 48.0f;
                const float ax = (float) ((st + a) * o.ppb), bx = (float) ((st + b) * o.ppb), ay = d == 0 ? low : top, by = d == 0 ? top : low;
                g.setColour(Colour(0xffffe14a)); Path curve; curve.startNewSubPath(ax, ay);
                for (int k = 1; k <= 40; ++k) { const float u = k / 40.0f, v = std::sqrt(d == 0 ? u : 1.0f - u); curve.lineTo(ax + (bx - ax) * u, low + (top - low) * v); }
                g.strokePath(curve, PathStrokeType(2.0f)); g.fillEllipse(ax - 4, ay - 4, 8, 8); g.fillEllipse(bx - 4, by - 4, 8, 8);
            }
            g.setColour(Colours::red); g.fillRect((int) ((o.secStart(o.cur) + o.pos) * o.ppb), 0, 2, getHeight());
        }
        // -1 tepi kiri, 1 tepi kanan, 0 bukan tepi
        int edgeAt(Point<int> p, int& index) {
            auto& v = o.sec().notes;
            for (int i = (int) v.size(); --i >= 0;) {
                if (v[i].track != o.track) continue;
                const auto r = rect(v[i], o.cur).expanded(2, 0);
                if (!r.contains(p)) continue;
                const int zone = jlimit(2, 5, r.getWidth() / 4);
                index = i;
                return p.x >= r.getRight() - zone ? 1 : p.x < r.getX() + zone ? -1 : 0;
            }
            return 0;
        }
        void collect() {   // semua not yang diblok, dari section mana pun
            moving.clear();
            for (int s = 0; s < numAll; ++s) for (int i = 0; i < (int) o.secs[s].notes.size(); ++i)
                if (o.secs[s].notes[i].sel && o.secs[s].notes[i].track == o.track) moving.push_back({ s, i, o.secs[s].notes[i] });
        }
        int fadeEnd = 0;   // 0 = garis baru, 1 = titik awal, 2 = titik akhir, -1 = tidak ada
        void fadeDrag(int x) {
            if (fadeEnd < 0) return;
            auto& c = o.sec(); const double len = c.bars * o.barLen(), gap = 0.25;
            auto& fd = c.fade[o.track]; double& a = fd[o.fadeMode == 1 ? 0 : 2]; double& b = fd[o.fadeMode == 1 ? 1 : 3];
            const double t = jlimit(0.0, len, o.localBeat(x)), f = jlimit(0.0, len, o.localBeat(from.x));
            if (fadeEnd == 1) a = jmax(0.0, jmin(t, b - gap));
            else if (fadeEnd == 2) b = jmin(len, jmax(t, a + gap));
            else { a = jmin(f, t); b = jmax(f, t); }
            repaint();
        }
        void mouseMove(const MouseEvent& ev) override {
            if (o.fadeMode != 0) { setMouseCursor(MouseCursor::CrosshairCursor); return; }
            if (o.cur < numSec && !ev.mods.isAnyMouseButtonDown() && o.secAt(ev.x / o.ppb) != o.cur) {
                setMouseCursor(MouseCursor::NormalCursor); return;
            }
            int i = -1;
            setMouseCursor(edgeAt(ev.getPosition(), i) != 0 ? MouseCursor::LeftRightResizeCursor : MouseCursor::NormalCursor);
        }
        void mouseDown(const MouseEvent& ev) override {
            o.grabKeyboardFocus();   // tombol arah menggerakkan not
            from = ev.getPosition(); drawing = -1; hit = -1; right = ev.mods.isPopupMenu(); shifted = false; moving.clear();
            if (o.cur < numSec) o.focus(o.secAt(from.x / o.ppb));   // klik = pindah ke section itu
            if (o.fadeMode != 0) {   // klik kanan = hapus fade section ini
                if (right) { o.sec().fade.erase(o.track); repaint(); return; }
                const auto& fd = o.sec().fade[o.track]; const double a = fd[o.fadeMode == 1 ? 0 : 2], b = fd[o.fadeMode == 1 ? 1 : 3];
                fadeEnd = 0;
                if (b > a) {   // garis sudah ada: hanya titiknya yang bisa digeser
                    const double da = std::abs(o.localBeat(from.x) - a) * o.ppb, db = std::abs(o.localBeat(from.x) - b) * o.ppb;
                    fadeEnd = jmin(da, db) > 14.0 ? -1 : da <= db ? 1 : 2;
                }
                return;
            }
            auto& v = o.sec().notes;
            for (int i = (int) v.size(); --i >= 0;) if (v[i].track == o.track && rect(v[i], o.cur).contains(from)) { hit = i; break; }
            resizing = 0; adding = !right && (ev.mods.isCommandDown() || ev.mods.isShiftDown());
            if (right) return;
            if (hit >= 0 && !o.playing) o.blip(v[hit].key, v[hit].vel);   // klik kiri pada not = bunyikan
            if (adding) {   // CTRL / SHIFT: tambah atau lepas dari blok
                if (hit >= 0) { v[hit].sel = !v[hit].sel; if (!v[hit].sel) hit = -1; }
                kept.clear(); for (auto& s : o.secs) for (auto& n : s.notes) kept.push_back(n.sel);
                repaint(); return;
            }
            int edge = -1;
            if (const int side = edgeAt(from, edge); side != 0) {
                if (!v[edge].sel) { o.clearSel(); v[edge].sel = true; }
                hit = edge; resizing = side;
                collect();
                repaint(); return;
            }
            if (hit >= 0) { if (!v[hit].sel) { o.clearSel(); v[hit].sel = true; repaint(); } return; }
            const double at = o.localBeat(from.x);
            if (!o.drawMode || at < 0.0 || at >= o.length()) return;   // di jeda tidak menggambar
            o.clearSel();
            v.push_back({ o.track, jlimit(0, 127, 127 - from.y / rowH), std::floor(at / o.snapLen()) * o.snapLen(), o.snapLen(), true, o.newVel });
            drawing = (int) v.size() - 1; o.blip(v.back().key, v.back().vel); repaint();
        }
        void mouseDrag(const MouseEvent& ev) override {
            if (o.fadeMode != 0) { if (!right && o.cur < numSec) fadeDrag(ev.x); return; }
            auto& v = o.sec().notes;
            if (resizing != 0) {   // semua not yang diblok berubah sama panjang
                if (!ev.mouseWasDraggedSinceMouseDown()) return;
                if (!shifted) { o.silence(); shifted = true; }
                const double q = o.snapLen(); double d = (ev.x - from.x) / o.ppb;
                if (!ev.mods.isAltDown() && hit >= 0) for (auto& m : moving) if (m.s == o.cur && m.i == hit) {   // tepi yang ditarik menempel ke grid
                    const double edge = m.was.start + (resizing > 0 ? m.was.len : 0.0);
                    d = std::round((edge + d) / q) * q - edge;
                }
                for (auto& m : moving) if (m.i < (int) o.secs[m.s].notes.size()) {
                    auto& n = o.secs[m.s].notes[m.i]; const auto& was = m.was; const double shortest = jmin(q, was.len), end = was.start + was.len;
                    if (resizing > 0) n.len = jmax(shortest, was.len + d);
                    else { n.start = jlimit(0.0, end - shortest, was.start + d); n.len = end - n.start; }
                }
            }
            else if (drawing >= 0 && !right) { auto& n = v[drawing]; const double q = o.snapLen(); n.len = jmax(q, std::ceil((o.localBeat(ev.x) - n.start) / q) * q); }
            else if (!right && hit >= 0) { if (ev.mouseWasDraggedSinceMouseDown()) drag(ev); }
            else if ((right || adding || !o.drawMode) && ev.mouseWasDraggedSinceMouseDown()) {   // blok not
                band = Rectangle<int>(from, ev.getPosition()).expanded(1);
                size_t k = 0;
                for (int s = 0; s < numAll; ++s) for (auto& n : o.secs[s].notes) {
                    const bool shown = o.cur < numSec ? s < numSec : s == o.cur;
                    n.sel = (adding && k < kept.size() && kept[k]) || (shown && n.track == o.track && n.start < o.barsAll(s) * o.barLen() && band.intersects(rect(n, s)));
                    ++k;
                }
            }
            repaint();
        }
        void drag(const MouseEvent& ev) {   // geser semua not yang diblok
            auto& v = o.sec().notes;
            if (moving.empty()) { v[hit].sel = true; collect(); }
            const Moving* lead = nullptr;
            double first = 1.0e9, last = 1.0e9; int low = 127, high = 0;
            const double q = o.snapLen();
            for (auto& m : moving) {
                if (m.s == o.cur && m.i == hit) lead = &m;
                first = jmin(first, m.was.start); low = jmin(low, m.was.key); high = jmax(high, m.was.key);
                last = jmin(last, jmax(0.0, o.barsAll(m.s) * o.barLen() - m.was.start - jmin(q, m.was.len)));   // tidak keluar dari section
            }
            if (lead == nullptr) return;
            double dx = 0.0;
            if (std::abs(ev.x - from.x) >= 4) {   // geser naik/turun saja tidak mengubah posisi waktu
                dx = (ev.x - from.x) / o.ppb;
                if (!ev.mods.isAltDown()) dx = std::round((lead->was.start + dx) / q) * q - lead->was.start;   // ALT = geser bebas
            }
            dx = jlimit(-first, last, dx);
            const int dy = jlimit(-low, 127 - high, from.y / rowH - (int) std::floor(ev.y / (double) rowH));
            const int before = v[hit].key;
            if (!shifted && (dy != 0 || dx != 0.0)) { o.silence(); shifted = true; }
            for (auto& m : moving) if (m.i < (int) o.secs[m.s].notes.size()) { auto& n = o.secs[m.s].notes[m.i]; n.start = m.was.start + dx; n.key = m.was.key + dy; }
            if (v[hit].key != before && !o.playing) o.blip(v[hit].key, v[hit].vel);
        }
        void mouseUp(const MouseEvent& ev) override {
            band = {}; drawing = -1; moving.clear(); resizing = 0;
            if (o.fadeMode != 0) return;
            if (!ev.mouseWasDraggedSinceMouseDown()) {
                auto& v = o.sec().notes;
                if (right) {
                    if (hit >= 0 && !v[hit].sel) { o.clearSel(); v[hit].sel = true; }
                    o.editMenu(jmax(0.0, o.localBeat(from.x)));
                } else if (!adding) {
                    if (o.drawMode) { if (hit >= 0 && hit < (int) v.size()) { v.erase(v.begin() + hit); if (o.playing) o.silence(); } }
                    else { o.clearSel(); if (hit >= 0) v[hit].sel = true; else o.seek(o.localBeat(from.x)); }   // klik kosong: pilih posisi awal play
                }
            }
            hit = -1; repaint();
        }
    };
    Engine& e;
    struct Ticker : Timer { std::function<void()> f; void timerCallback() override { f(); } } autosave, midiPoll;
    bool midiDown[128] {};
    bool isPerc(int t) const {
        const String n = (t >= padBase ? strip(t)->inst.getText() : strip(t)->name.getText()).toLowerCase();
        return n.contains("drum") || n.contains("perc") || n.contains("rhythm") || n.contains("kit");
    }
    void playCtl(const CEvent& c) { if (!isPerc(c.track) && audible(c.track)) e.cEvent(c.track, c.type, c.val); }
    void pollMidi() {
        for (auto& c : e.takeCtl()) if (playing && tool[3].getToggleState() && !isPerc(c.track)) sec().events.push_back({ c.track, c.type, pos, c.val });   // keyboard MIDI: nyalakan tuts (channel 3); suaranya sudah dibunyikan Engine
        const bool run = playing || running;
        if (run && !e.head.playing) e.head.ppq = running ? livePos : pos;
        e.head.bpm = running ? (double) e.tempo.load() : tempo.getValue(); e.head.playing = run;
        for (int k = 0; k < 128; ++k) {
            const bool d = isShowing() && e.keys.isNoteOnForChannels(0xffff, k);
            if (d == midiDown[k]) continue;
            midiDown[k] = d;
            if (d) kb.noteOn(3, k, (e.inVel[k] > 0 ? e.inVel[k].load() : 100) / 127.0f); else kb.noteOff(3, k, 0.0f);
        }
    }
    VST3PluginFormat vst3; StringArray vstPaths; std::unique_ptr<AudioPluginInstance> tp[slots];
    bool rev[slots] {}, dly[slots] {};
    std::unique_ptr<PluginWindow> win[slots]; std::atomic<int> winWire[2] { {0}, {1} }; int tried[slots] {}; bool showNew[slots] {};
    std::multimap<String, std::unique_ptr<AudioPluginInstance>> spare; std::map<String, PluginDescription> descs; String tpPath[slots];
    static constexpr int poolMax = 48;
    bool dirty[slots] {}; String tpState[slots];
    static String poolKey(const String& path, const String& state) { return path + "|" + String::toHexString(state.hashCode64()); }
    void dropVst(int i) {
        if (dirty[i]) grab(i);
        dirty[i] = false; win[i].reset(); e.cOff(i); e.setTrackVst(i, nullptr);
        if (tp[i] && (int) spare.size() < poolMax) spare.emplace(poolKey(tpPath[i], vstState[i]), std::move(tp[i]));   // tetap di memori
        tp[i].reset(); tried[i] = 0;
    }
    String vstState[slots]; bool wasOpen[slots] {};
    void grab(int i) {
        if (!tp[i]) return;
        MemoryBlock m; tp[i]->getStateInformation(m); vstState[i] = m.toBase64Encoding();
    }
    void grabAll() { for (int i = 0; i < slots; ++i) grab(i); }
    void watchVst() {   // ambil pengaturan saat jendela VST ditutup
        for (int i = 0; i < slots; ++i) {
            const bool open = win[i] && win[i]->isVisible();
            if (!open && wasOpen[i]) grab(i);
            wasOpen[i] = open;
        }
    }
    void showVst(int i) {
        if (!tp[i]) return;
        dirty[i] = true;   // setelan mungkin diubah
        if (!win[i]) { win[i] = std::make_unique<PluginWindow>(*tp[i], winWire); win[i]->save.setVisible(false);
            if (auto* b = dynamic_cast<PluginWindow::Body*>(win[i]->getContentComponent())) b->fit(); }
        win[i]->setVisible(true); stayAbove(*win[i], *this); win[i]->toFront(true);
        win[i]->setMinimised(false); if (win[i]->getY() < 40 || win[i]->getX() < 0) win[i]->setTopLeftPosition(60, 60);   // jangan sampai di luar layar
    }
    std::function<void(PopupMenu&, int)> padItems; std::function<bool(int)> loopPlay; String padTitle[numPads];
    TextButton padB[numPads]; TextButton back { "KEMBALI" }, toStyle { "< EDIT STYLE" }; int lastSec = 0;
    void padView() {
        const bool pad = cur >= numSec;
        for (auto& b : secB) b.setVisible(!pad);
        for (auto* c : std::initializer_list<Component*> { &title, &toFolder, &open, &preview, &picture, &meter, &root }) c->setVisible(!pad);
        toStyle.setVisible(pad); plus.setVisible(!pad); minus.setVisible(!pad);
        for (auto* st : strips) st->setVisible(!pad);
        for (int i = 0; i < padStrips.size(); ++i) { padStrips[i]->setVisible(pad && i == cur - numSec); padStrips[i]->setBounds(0, 0, 210, 150); }
        if (pad) mixView.setViewPosition(0, 0);
    }
    Slider gridScroll { Slider::LinearHorizontal, Slider::NoTextBox };
    std::function<void()> onBack; File current, saveDir; String lastXml;
    CSection secs[numAll]; std::vector<CNote> clip; std::vector<int> clipAt;   // clipAt: jarak section dari section pertama
    int cur = 0, track = 0, tracks = 8, lastClick = -1, newVel = 100; std::map<int, int> recVel; double ppb = 100, pos = 0, lastMs = 0; bool drawMode = true, playing = false;
    Label title; Slider tempo { Slider::IncDecButtons, Slider::TextBoxLeft }, zoom { Slider::LinearHorizontal, Slider::NoTextBox }, keyScroll { Slider::LinearVertical, Slider::NoTextBox };
    ComboBox meter, root, snap, barBox; Slider velBox { Slider::IncDecButtons, Slider::TextBoxLeft }; TextButton toFolder { "KE" };
    TextButton save { "SIMPAN" }, open { "BUKA" }, preview { "PREVIEW" }, plus { "+" }, minus { "-" };
    TextButton tool[6] { TextButton(String::fromUTF8("\xe2\x86\x96 SELECT")), TextButton(String::fromUTF8("\xe2\x9c\x8e DRAW")), TextButton("METRONOME"), TextButton("RECORD"), TextButton("PLAY"), TextButton("STOP") };
    TextButton undoB { String::fromUTF8("\xe2\x86\xb6 UNDO") };
    TextButton secB[numSec]; ImageComponent picture; File pictureFile;
    struct RollView : Viewport { std::function<void()> moved; void visibleAreaChanged(const Rectangle<int>&) override { if (moved) moved(); } };
    struct Ruler : Component {
        StyleCreator& o; Ruler(StyleCreator& s) : o(s) {}
        static constexpr int head = 13;   // tinggi baris nama section
        void mouseDown(const MouseEvent& ev) override {
            o.grabKeyboardFocus();
            const double t = (ev.x + o.view.getViewPositionX()) / o.ppb;
            if (o.cur < numSec) o.focus(o.secAt(t));
            if (ev.mods.isPopupMenu() && ev.y < head) { o.headerMenu(o.cur); return; }   // klik kanan judul merah
            if (ev.y >= head) { o.seek(t - o.secStart(o.cur)); return; }
            // klik judul merah: blok semua not track ini di section itu (CTRL/SHIFT = tambah)
            if (!ev.mods.isCommandDown() && !ev.mods.isShiftDown()) o.clearSel();
            for (auto& n : o.sec().notes) if (n.track == o.track) n.sel = true;
            o.seek(0.0);
        }
        void paint(Graphics& g) override {
            g.fillAll(Colour(0xff1b1e27));
            const int x0 = o.view.getViewPositionX(), rest = getHeight() - head;
            const double bar = o.barLen();
            const bool pad = o.cur >= numSec;
            for (int s = pad ? o.cur : 0; s <= (pad ? o.cur : numSec - 1); ++s) {
                const double start = o.secStart(s), len = o.barsAll(s) * bar;
                const int x = roundToInt(start * o.ppb) - x0, w = roundToInt(len * o.ppb);
                if (x > getWidth()) break;
                if (x + w + bar * o.ppb < 0) continue;
                g.setColour(Colour(s == o.cur ? 0xffe06666 : 0xff9c4a4a)); g.fillRect(x + 1, 0, w - 2, head - 1);
                g.setColour(Colours::white); g.setFont(FontOptions(11.0f, Font::bold));
                g.drawText(secName(s), x, 0, w, head, Justification::centred);
                g.setFont(FontOptions(10.0f));
                for (int b = 0; b * bar < len; ++b) {
                    const int bx = x + roundToInt(b * bar * o.ppb), bw = roundToInt(jmin(bar, len - b * bar) * o.ppb);
                    const bool extra = b * bar >= o.secs[s].bars * bar - 0.001;
                    g.setColour(Colour(extra ? 0xffe8d27a : 0xffcfe3df)); g.fillRect(bx + 1, head, bw - 2, rest);
                    g.setColour(Colours::black); g.drawText(extra ? String("MIDI +") : "Measure " + String(b + 1), bx, head, bw, rest, Justification::centred);
                }
            }
            g.setColour(Colours::red); g.fillRect((int) ((o.secStart(o.cur) + o.pos) * o.ppb) - x0 - 3, 0, 8, head);
        }
    };
    Grid grid { *this }; RollView view; Ruler ruler { *this }; Viewport mixView; Component mixer; OwnedArray<CStrip> strips;
    MidiKeyboardState kb;
    struct Keys : Component {
        StyleCreator& o; const int& rowH = o.rowH; int held = -1; std::bitset<128> shown;
        Keys(StyleCreator& s) : o(s) {}
        int keyAt(Point<int> p) const {   // tuts hitam hanya setengah lebar; sisanya milik tuts putih di atas/bawahnya
            const int yy = jmax(0, p.y + o.view.getViewPositionY()); int k = jlimit(0, 127, 127 - yy / rowH);
            if (MidiMessage::isMidiNoteBlack(k) && p.x >= getWidth() / 2) k += yy % rowH < rowH / 2 ? 1 : -1;
            return jlimit(0, 127, k);
        }
        void paint(Graphics& g) override {
            g.setFont(FontOptions(11.0f));
            for (int k = 0; k < 128; ++k) {
                const int y = (127 - k) * rowH - o.view.getViewPositionY();
                if (y + rowH < 0 || y > getHeight()) continue;
                auto colour = [this](int n, Colour normal) { return o.kb.isNoteOnForChannels(0xffff, n) ? Colour(0xff8fd8ff) : normal; };
                if (MidiMessage::isMidiNoteBlack(k)) {
                    const int w = getWidth() / 2, half = rowH / 2;
                    g.setColour(colour(k + 1, Colours::white)); g.fillRect(w, y, getWidth() - w, half);
                    g.setColour(colour(k - 1, Colours::white)); g.fillRect(w, y + half, getWidth() - w, rowH - half);
                    g.setColour(Colour(0xff777777)); g.fillRect(w, y + half, getWidth() - w, 1);
                    g.setColour(colour(k, Colour(0xff151515))); g.fillRect(0, y, w, rowH);
                } else {
                    g.setColour(colour(k, Colours::white)); g.fillRect(0, y, getWidth(), rowH);
                    if (k > 0 && !MidiMessage::isMidiNoteBlack(k - 1)) { g.setColour(Colour(0xff777777)); g.fillRect(0, y + rowH - 1, getWidth(), 1); }
                }
                if (k % 12 == 0) { g.setColour(Colours::black); g.drawText("C" + String(k / 12 - 1), 0, y, getWidth() - 4, rowH, Justification::right); }
            }
        }
        void press(int k) {
            if (k == held) return;
            if (held >= 0) o.kb.noteOff(1, held, 0.0f);
            held = k; if (k >= 0) o.kb.noteOn(1, k, 0.8f);
            repaint();
        }
        void mouseDown(const MouseEvent& ev) override { press(keyAt(ev.getPosition())); }
        void mouseDrag(const MouseEvent& ev) override { press(keyAt(ev.getPosition())); }
        void mouseUp(const MouseEvent&) override { press(-1); }
        void mouseWheelMove(const MouseEvent& ev, const MouseWheelDetails& w) override {
            const auto local = ev.getEventRelativeTo(&o.view);
            if (ev.mods.isCtrlDown()) o.zoomRows(w.deltaY, local.y); else o.view.mouseWheelMove(local, w);
        }
        void refresh() {
            std::bitset<128> now; for (int k = 0; k < 128; ++k) now[(size_t) k] = o.kb.isNoteOnForChannels(0xffff, k);
            if (now != shown) { shown = now; repaint(); }
        }
    } keys { *this };
    std::unique_ptr<FileChooser> chooser; std::map<int, double> recording;

    std::vector<CSection> last; std::vector<std::vector<CSection>> history;   // riwayat UNDO
    std::vector<CSection> snapshot() const { return { secs, secs + numAll }; }
    void resetHistory() { history.clear(); last = snapshot(); }
    void commit() {   // simpan satu langkah setiap kali not / jumlah bar selesai diubah
        if (ModifierKeys::currentModifiers.isAnyMouseButtonDown() || !recording.empty()) return;
        auto note = [](const CNote& a, const CNote& b) { return a.track == b.track && a.key == b.key && a.start == b.start && a.len == b.len && a.vel == b.vel; };
        auto event = [](const CEvent& a, const CEvent& b) { return a.track == b.track && a.type == b.type && a.start == b.start && a.val == b.val; };
        bool same = true;
        for (int i = 0; same && i < numAll; ++i)
            same = secs[i].bars == last[(size_t) i].bars && std::equal(secs[i].notes.begin(), secs[i].notes.end(), last[(size_t) i].notes.begin(), last[(size_t) i].notes.end(), note)
                && std::equal(secs[i].events.begin(), secs[i].events.end(), last[(size_t) i].events.begin(), last[(size_t) i].events.end(), event);
        if (same) return;
        history.push_back(std::move(last)); last = snapshot();
        if (history.size() > 100) history.erase(history.begin());
    }
    void undo() {
        commit();
        if (history.empty()) return;
        silence(); grid.drawing = grid.hit = -1; grid.resizing = 0; grid.moving.clear();
        last = std::move(history.back()); history.pop_back();
        for (int i = 0; i < numAll; ++i) { secs[i].bars = last[(size_t) i].bars; secs[i].notes = last[(size_t) i].notes; secs[i].events = last[(size_t) i].events; }
        clearSel(); fit();
    }
    void zoomRows(float delta, int y) {   // zoom atas-bawah, not di bawah mouse tetap di tempat
        if (delta == 0.0f) return;
        const double at = (view.getViewPositionY() + y) / (double) rowH;
        rowH = jlimit(6, 40, rowH + (delta > 0 ? 1 : -1) * jmax(1, rowH / 8));
        fit();
        view.setViewPosition(view.getViewPositionX(), roundToInt(at * rowH) - y);
        keys.repaint();
    }

    static String secName(int i) { return i >= numSec ? "PAD " + String(i - numSec + 1) : i < 8 ? "INTRO " + String(i + 1) : i < 16 ? "VAR " + String(i - 7) : i < 20 ? "FILL " + String(i - 15) : i == 20 ? String("BREAK") : "END " + String(i - 20); }
    static File docs() { return File::getSpecialLocation(File::userDocumentsDirectory); }
    CSection& sec() { return secs[cur]; }
    double barLen() const { const String m = meter.getText(); return m.getIntValue() * 4.0 / jmax(1, m.fromFirstOccurrenceOf("/", false, false).getIntValue()); }
    double snapLen() const { return 4.0 / jmax(1, snap.getSelectedId()); }
    double barsAll(int i) const { return secs[i].bars + (i < numSec ? secs[i].midiPlus : 0); }   // termasuk bar MIDI Plus
    double length() { return barsAll(cur) * barLen(); }
    // ---- satu timeline: semua section berjajar, jeda 1 bar di antaranya ----
    // Fade: garis pensil mengatur velocity not (dalam ketukan, relatif awal section)
    int fadeMode = 0; TextButton fadeB[2];
    float fadeAt(int i, double t, int tr) const {
        const auto it = secs[i].fade.find(tr); if (it == secs[i].fade.end()) return 1.0f;
        const auto& f = it->second; const double bl = barLen(); double g = 1.0;
        if (f[1] > f[0] && t >= std::floor(f[0] / bl) * bl - 0.001 && t < f[1]) g *= std::sqrt(jlimit(0.0, 1.0, (t - f[0]) / (f[1] - f[0])));
        if (f[3] > f[2] && t > f[2] && t < std::ceil(f[3] / bl) * bl - 0.001) g *= std::sqrt(1.0 - jlimit(0.0, 1.0, (t - f[2]) / (f[3] - f[2])));
        return (float) g;
    }
    CNote faded(CNote n, int i) const { n.vel = roundToInt(n.vel * fadeAt(i, n.start, n.track)); return n; }
    double secStart(int i) const {
        double t = 0.0;
        if (i < numSec) for (int k = 0; k < i; ++k) t += (barsAll(k) + 1.0) * barLen();
        return t;   // PAD berdiri sendiri
    }
    int secAt(double t) const { int s = 0; while (s < numSec - 1 && t >= secStart(s + 1)) ++s; return s; }
    double total() const { return cur >= numSec ? secs[cur].bars * barLen() : secStart(numSec - 1) + barsAll(numSec - 1) * barLen(); }
    double localBeat(int x) const { return x / ppb - secStart(cur); }   // x di grid -> ketukan di section aktif
    bool anySel() const { for (auto& s : secs) for (auto& n : s.notes) if (n.sel) return true; return false; }

    StyleCreator(Engine& en) : e(en) {
        setSize(1900, 872);
        for (auto* c : std::initializer_list<Component*> { &title, &tempo, &meter, &root, &save, &open, &preview, &picture, &zoom, &view, &mixView, &keys, &keyScroll }) addAndMakeVisible(c);
        title.setText("New Style", dontSendNotification); title.setEditable(true);
        title.setColour(Label::backgroundColourId, Colours::white); title.setColour(Label::textColourId, Colours::black); title.setColour(Label::textWhenEditingColourId, Colours::black);
        title.setBounds(10, 8, 270, 36); addAndMakeVisible(back); back.setBounds(286, 8, 86, 36); back.onClick = [this] { if (onBack) onBack(); };
        vstPaths = vst3.searchPathsForPlugins(vst3.getDefaultLocationsToSearch(), true, false); tempo.setRange(40, 240, 1); tempo.setValue(110); tempo.setTextValueSuffix(" BPM"); tempo.setBounds(380, 8, 220, 36);
        int id = 0; for (auto* m : { "2/4", "3/4", "4/4", "5/4", "6/8", "7/8", "12/8" }) meter.addItem(m, ++id);
        meter.setSelectedId(3); meter.setBounds(610, 8, 110, 36); meter.onChange = [this] { fit(); };
        for (int n = 0; n < 12; ++n) root.addItem(MidiMessage::getMidiNoteName(n, true, false, 4), n + 1);
        root.setSelectedId(1); root.setBounds(730, 8, 110, 36);
        save.setBounds(850, 8, 110, 36); addAndMakeVisible(toFolder); toFolder.setBounds(964, 8, 46, 36); open.setBounds(1018, 8, 110, 36);
        toFolder.onClick = [this] { folderMenu(); }; save.onClick = [this] { saveStyle(); }; open.onClick = [this] { openStyle(); };
        preview.setBounds(1800, 4, 90, 49); picture.setBounds(preview.getBounds()); picture.setInterceptsMouseClicks(false, false);
        preview.onClick = [this] {
            PopupMenu m; m.addItem("Add picture...", [this] {
                chooser = std::make_unique<FileChooser>("Pilih gambar", docs(), "*.png;*.jpg;*.jpeg;*.gif");
                chooser->launchAsync(FileBrowserComponent::openMode | FileBrowserComponent::canSelectFiles, [this](const FileChooser& c) {
                    if (c.getResult().existsAsFile()) setPicture(c.getResult()); }); });
            m.showMenuAsync(PopupMenu::Options().withTargetComponent(preview)); };
        for (int i = 0; i < 6; ++i) { addAndMakeVisible(tool[i]); tool[i].setBounds(480 + i * 112, 58, 108, 38); }
        for (int i = 0; i < 2; ++i) {
            auto& b = fadeB[i]; addAndMakeVisible(b); b.setBounds(1152 + i * 32, 58, 30, 38); b.setWantsKeyboardFocus(false);
            b.setButtonText(String::fromUTF8(i == 0 ? "\xe2\x9c\x8e\xe2\x95\xb1" : "\xe2\x9c\x8e\xe2\x95\xb2"));
            b.onClick = [this, i] { fadeMode = fadeMode == i + 1 ? 0 : i + 1; for (int k = 0; k < 2; ++k) fadeB[k].setToggleState(fadeMode == k + 1, dontSendNotification); };
        }
        addAndMakeVisible(undoB); undoB.setBounds(368, 58, 108, 38); undoB.setWantsKeyboardFocus(false); undoB.onClick = [this] { undo(); };
        addAndMakeVisible(barBox); barBox.setBounds(220, 58, 130, 38); barBox.setEditableText(true); barBox.setWantsKeyboardFocus(false);
        { int n = 0; for (int v : { 1, 2, 3, 4, 8, 16, 32, 64, 100, 999 }) barBox.addItem(String(v), ++n); }
        barBox.onChange = [this] { setBars(cur, barBox.getText().replaceCharacter(',', '.').getDoubleValue()); };
        for (int d = 1; d <= 128; d *= 2) snap.addItem(d == 1 ? String("Grid 1") : "Grid 1/" + String(d), d);
        snap.setSelectedId(16); addAndMakeVisible(snap); snap.setBounds(1570, 58, 140, 38); snap.onChange = [this] { grid.repaint(); };
        zoom.setRange(8, 800, 1); zoom.setValue(ppb); zoom.setBounds(1220, 62, 260, 30); zoom.onValueChange = [this] { zoomTime(zoom.getValue(), 0); };
        tool[0].onClick = [this] { setDraw(false); }; tool[1].onClick = [this] { setDraw(true); };
        tool[2].setClickingTogglesState(true); tool[3].setClickingTogglesState(true);
        tool[4].onClick = [this] { silence(); playing = true; if (pos >= length()) pos = 0; restart(pos); timerCallback(); startTimer(5); };
        tool[5].onClick = [this] { stopPlay(); };
        for (int i = 0; i < numSec; ++i) {
            addAndMakeVisible(secB[i]); secB[i].setButtonText(secName(i)); secB[i].setBounds(10 + i * 1880 / numSec, 108, 73, 32);
            secB[i].setTriggeredOnMouseDown(true);
            secB[i].onClick = [this, i] { const bool menu = ModifierKeys::currentModifiers.isPopupMenu();  select(i); if (menu) sectionMenu(i); };
        }
        for (int i = 0; i < numPads; ++i) {
            addAndMakeVisible(padB[i]); padB[i].setButtonText(secName(numSec + i)); padB[i].setBounds(1150 + i * 94, 8, 90, 36);
            padB[i].setWantsKeyboardFocus(false); padB[i].setTriggeredOnMouseDown(true);
            padB[i].onClick = [this, i] { const bool menu = ModifierKeys::currentModifiers.isPopupMenu();  select(numSec + i);
                if (menu) sectionMenu(numSec + i);
                else if (!(loopPlay && loopPlay(i)) && !playPad(i)) { const int keys4[] = { 49, 39, 54, 56 }; e.pad(keys4[i]); } };
        }
        addChildComponent(toStyle); toStyle.setBounds(10, 108, 160, 32); toStyle.setWantsKeyboardFocus(false); toStyle.onClick = [this] { select(lastSec); };
        padTick.f = [this] { padRun(); };
        view.setViewedComponent(&grid, false); view.setScrollBarsShown(true, false, false, true); view.setBounds(86, 166, 1804, 480);
        addAndMakeVisible(ruler); ruler.setBounds(86, 141, 1804, 25);
        view.moved = [this] { ruler.repaint(); keys.repaint();
            keyScroll.setValue(1.0 - view.getViewPositionY() / (double) jmax(1, grid.getHeight() - view.getMaximumVisibleHeight()), dontSendNotification);
            gridScroll.setValue(view.getViewPositionX() / (double) jmax(1, grid.getWidth() - view.getMaximumVisibleWidth()), dontSendNotification); };
        addAndMakeVisible(gridScroll); gridScroll.setBounds(86, 648, 1804, 20); gridScroll.setRange(0.0, 1.0);
        gridScroll.onValueChange = [this] { view.setViewPosition((int) (gridScroll.getValue() * jmax(0, grid.getWidth() - view.getMaximumVisibleWidth())), view.getViewPositionY()); };
        mixView.setViewedComponent(&mixer, false); mixView.setScrollBarsShown(false, true); mixView.setBounds(10, 702, 1880, 168);
        mixer.addAndMakeVisible(minus); minus.onClick = [this] { askRemoveTrack(); };
        mixer.addAndMakeVisible(plus); plus.onClick = [this] { if (tracks < maxTracks) { addStrip(tracks); ++tracks; layoutMixer(); } };
        const char* names[] = { "Rhythm", "Bass", "Chord 1", "Chord 2", "Pad", "Phrase 1", "Phrase 2", "Drums" };
        for (int i = 0; i < tracks; ++i) { addStrip(i); strip(i)->name.setText(names[i], dontSendNotification); }
        layoutMixer();
        keys.setBounds(30, 166, 52, 480); keyScroll.setBounds(8, 166, 18, 480); keyScroll.setRange(0.0, 1.0);
        keyScroll.onValueChange = [this] { view.setViewPosition(view.getViewPositionX(), roundToInt((1.0 - keyScroll.getValue()) * jmax(0, grid.getHeight() - view.getMaximumVisibleHeight()))); };
        addAndMakeVisible(velBox); velBox.setRange(1, 127, 1); velBox.setValue(newVel, dontSendNotification);
        velBox.setTextBoxStyle(Slider::TextBoxLeft, false, 70, 26); velBox.setBounds(948, 673, 182, 26);   // tengah bawah grid
        velBox.onValueChange = [this] {
            newVel = roundToInt(velBox.getValue());
            for (auto& s : secs) for (auto& n : s.notes) if (n.sel) n.vel = newVel;
            grid.repaint(); };
        // tombol arah hanya untuk not: slider dan viewport tidak boleh mengambil fokus keyboard
        setWantsKeyboardFocus(true);
        for (auto* c : std::initializer_list<Component*> { &view, &view.getVerticalScrollBar(), &view.getHorizontalScrollBar(), &mixView, &mixView.getHorizontalScrollBar(), &tempo, &zoom, &keyScroll, &gridScroll, &velBox, &meter, &root, &snap })
            c->setWantsKeyboardFocus(false);
        kb.addListener(this);
        addChildComponent(sheet); sheet.setBounds(10, 144, 1880, 524);
        setDraw(true); select(0); resetHistory();
        view.setViewPosition(0, (127 - 72) * rowH);
        lastXml = makeXml()->toString();
        midiPoll.f = [this] { pollMidi(); keys.refresh(); syncVel(); commit(); }; midiPoll.startTimer(20);
        autosave.f = [this] { watchVst(); autoSave(); }; autosave.startTimer(1000);
        live.f = [this] { liveTick(); };
        for (int p = 0; p < numPads; ++p) { addStrip(padBase + p); padStrips[p]->name.setText("PAD " + String(p + 1), dontSendNotification); padStrips[p]->cta.setVisible(false); padStrips[p]->cta.setSelectedId(1); }
        loadPads(); resetHistory(); padView();
    }
    ~StyleCreator() override {
        live.stopTimer(); warm.stopTimer(); padTick.stopTimer(); padStop(); midiPoll.stopTimer(); autosave.stopTimer(); grabAll(); autoSave(); kb.removeListener(this); for (auto& w : win) w.reset();
        for (int i = 0; i < slots; ++i) e.setTrackVst(i, nullptr);
    }
    void paint(Graphics& g) override { g.fillAll(Colour(0xff333849)); g.setColour(Colours::white); g.drawText("ZOOM", 1486, 62, 60, 30, Justification::left); g.drawText("BAR", 172, 58, 44, 38, Justification::centredRight);
        g.setColour(Colour(0xff111111)); g.fillRoundedRectangle(838.0f, 671.0f, 300.0f, 30.0f, 5.0f);
        g.setColour(Colours::white); g.drawRoundedRectangle(838.0f, 671.0f, 300.0f, 30.0f, 5.0f, 1.0f); g.drawText("VELOCITY", 848, 671, 96, 30, Justification::centredLeft); }
    void visibilityChanged() override {
        if (isVisible()) { padStop(); for (int i = 0; i < tracks; ++i) setup(i); setupPads(); e.creatorTrack = track; }
        else { stopPlay(); grabAll(); autoSave(); e.creatorTrack = -1; for (auto& w : win) if (w) w->setVisible(false); }
    }
    void addStrip(int i) {
        auto* s = (i >= padBase ? padStrips : strips).add(new CStrip()); mixer.addAndMakeVisible(s);
        for (auto* c : std::initializer_list<Component*> { &s->name, &s->inst, &s->cta, &s->efx, &s->revK, &s->dlyK, &s->db, &s->solo, &s->mute }) s->addAndMakeVisible(c);
        s->name.setText("Track " + String(i + 1), dontSendNotification); s->name.setEditable(false, true); s->name.setJustificationType(Justification::centred);
        s->name.addMouseListener(this, false);
        fillInstruments(s->inst);
        s->inst.setTextWhenNothingSelected("Instrument"); s->inst.onChange = [this, i] { dropVst(i); vstState[i].clear(); showNew[i] = true; setup(i); pick(i); };
        s->cta.addItem("Bypass", 1); s->cta.addItem("Inherit Chord", 2); s->cta.setSelectedId(i == 0 || i == 7 ? 1 : 2);
        s->efx.onClick = [this, i] { efxMenu(i); };
        s->addChildComponent(s->drumB); s->drumB.setWantsKeyboardFocus(false);
        if (i < maxTracks) {   // track drum / perkusi = yang tidak ikut chord (Bypass)
            s->drumB.onClick = [this, i] { openDrum(i); };
            s->cta.onChange = [s] { s->setDrumMode(s->cta.getSelectedId() == 1); };
            s->setDrumMode(s->cta.getSelectedId() == 1);
        }
        for (auto* k : { &s->revK, &s->dlyK }) { k->setRange(0, 100, 1); k->onValueChange = [this, s, i] {
            rev[i] = s->revK.getValue() > 0; dly[i] = s->dlyK.getValue() > 0; s->repaint(); applyFx(i); }; }
        for (auto* c : { &s->vol, &s->revK, &s->dlyK }) c->setWantsKeyboardFocus(false);
        s->vol.setRange(-26, 12, 1); s->vol.setValue(0); s->db.setEditable(true); s->db.setJustificationType(Justification::centred); s->db.setText("0 dB", dontSendNotification);
        s->db.setColour(Label::backgroundColourId, Colour(0xff2d313c)); s->db.setColour(Label::textColourId, Colours::white); s->db.setColour(Label::textWhenEditingColourId, Colours::white);
        s->db.onTextChange = [s] { s->vol.setValue(s->db.getText().getDoubleValue()); s->db.setText(String(roundToInt(s->vol.getValue())) + " dB", dontSendNotification); };
        s->vol.onValueChange = [this, s, i] { s->db.setText(String(roundToInt(s->vol.getValue())) + " dB", dontSendNotification); setup(i); };
        s->solo.setClickingTogglesState(true); s->mute.setClickingTogglesState(true);
    }
    static int presetId(int k) { return k < 999 ? k + 1 : 100000 + k; }   // 1000..1999 dipakai VST
    static bool isVstId(int id) { return id >= 1000 && id < 100000; }
    void fillInstruments(ComboBox& box) {
        const int id = box.getSelectedId();
        box.clear(dontSendNotification);
        const auto p = e.presets();
        for (int k = 0; k < p.size(); ++k) box.addItem(p[k], presetId(k));
        for (int k = 0; k < vstPaths.size(); ++k) box.addItem("VST: " + File(vstPaths[k]).getFileNameWithoutExtension(), 1000 + k);
        box.setSelectedId(id, dontSendNotification);
    }
    void refreshInstruments() { for (auto* s : strips) fillInstruments(s->inst); for (auto* s : padStrips) fillInstruments(s->inst); }
    StringArray trackNames() const { StringArray a; for (auto* s : strips) a.add(s->name.getText()); return a; }
    // ---- pemutar layar utama ----
    Ticker live; bool liveOn = false, running = false; int liveSec = 8, liveVar = 8, liveNext = -1, plusSec = -1, liveWant = -1; int64 liveWhen = 0; double livePos = 0; int64 liveAt = 0;
    struct Voice { int track, key; double end; CNote src; int64 offAt; int id; }; int voiceId = 0; std::vector<Voice> voices; int chordSeen = -1;
    bool hasNotes() const { for (int i = 0; i < numSec; ++i) if (!secs[i].notes.empty()) return true; return false; }
    // ---- PAD: sekali putar dari layar utama, mengikuti chord ----
    struct PadNote { int pad, track, key, vel; double start, end; bool on; };
    String padLabel(int p) {   // tulisan tombol PAD di layar utama
        return padTitle[p].isNotEmpty() ? padTitle[p] : "PAD " + String(p + 1);
    }
    std::vector<PadNote> padNotes; double padPos[numPads] {}; int64 padAt[numPads] {}; Ticker padTick;
    void padStop(int pad = -1) {
        for (int i = (int) padNotes.size(); --i >= 0;) {
            auto& n = padNotes[(size_t) i];
            if (pad >= 0 && n.pad != pad) continue;
            if (n.on) e.cNote(n.track, n.key, 0);
            e.flush(n.track);
            padNotes.erase(padNotes.begin() + i);
        }
    }
    bool playPad(int p) {   // false: pad kosong
        const auto& src = secs[numSec + p];
        if (src.notes.empty()) return false;
        padStop(p); e.flush(padBase + p); padPos[p] = -nudgeBeat; padAt[p] = e.clock.load(); e.wake();
        const double len = src.bars * barLen();
        for (auto& n : src.notes) if (n.start < len && audible(n.track)) {
            setup(n.track);
            padNotes.push_back({ p, n.track, n.key, n.vel, n.start, jmin(len, n.start + n.len), false });
        }
        padTick.startTimer(5); return true;
    }
    void padRun() {
        const int64 target = e.clock.load() + lead(); perBeat = samplesPerBeat(e.tempo);
        for (int p = 0; p < numPads; ++p) {
            bool active = false; for (auto& n : padNotes) active = active || n.pad == p;
            if (!active) continue;
            const double before = padPos[p], to = before + (double) (target - padAt[p]) / perBeat;
            base = padAt[p]; baseBeat = before; padPos[p] = to; padAt[p] = target;
            for (auto& c : secs[numSec + p].events) if (c.start > before && c.start <= to && !isPerc(c.track) && audible(c.track)) e.schedule(atBeat(c.start), Engine::dueCtl, c.track, c.type, (float) c.val);
            for (int i = (int) padNotes.size(); --i >= 0;) {
                auto& n = padNotes[(size_t) i];
                if (n.pad != p) continue;
                if (!n.on && to >= n.start) { n.on = true; e.schedule(atBeat(n.start), Engine::dueOn, n.track, n.key, n.vel / 127.0f); }
                if (n.on && to >= n.end) { const int t = n.track; const int64 at = atBeat(n.end);
                    e.schedule(at, Engine::dueOff, t, n.key, 0.0f); padNotes.erase(padNotes.begin() + i);
                    bool more = false; for (auto& m : padNotes) more = more || m.track == t; if (!more) e.schedule(at, Engine::dueReset, t, 0, 0.0f); }
            }
        }
        if (padNotes.empty()) padTick.stopTimer();
    }
    void liveEnable(bool on) {
        liveSilence(); e.resetExpr(); running = false; liveNext = -1; liveWant = -1; liveOn = on; e.external = on;
        if (on) { for (int i = 0; i < tracks; ++i) setup(i); if (secs[liveVar].notes.empty()) liveVar = 8; liveSec = liveVar; live.startTimer(5); }
        else live.stopTimer();
    }
    void liveLoad(const File& f) {
        liveSilence();
        if (current != f) { refreshInstruments(); loadStyle(f); }
        e.tempo = roundToInt(tempo.getValue()); liveEnable(true);
    }
    void liveSelect(int i) {
        if (i >= 8 && i < 16) liveVar = i;
        if (running && i < numSec) {   // diterima sekarang, pindah tepat di ketukan berikutnya
            if (i == liveSec) { liveNext = -1; liveWant = -1; return; }
            const double spb = samplesPerBeat(e.tempo), heard = livePos - (double) (liveAt - e.clock.load()) / spb;
            const double frac = heard - std::floor(heard);
            liveWant = i; liveWhen = e.clock.load() + (frac < 0.12 ? 0 : (int64) ((1.0 - frac) * spb));   // telat sedikit = langsung
            if (frac < 0.12) liveSwitch(); }
        else if (running) liveNext = i; else liveSec = i;
    }
    void liveSwitch() {
            const int i = liveWant; liveWant = -1;
            double heard = jmax(0.0, livePos - (double) (liveAt - e.clock.load()) / samplesPerBeat(e.tempo));
            if (std::abs(heard - std::round(heard)) < 0.12) heard = std::round(heard);   // pas di ketukan, drum ketukan itu ikut berbunyi
            liveSilence(); const bool fromStart = i < 8 || i >= 21;   // Intro / Ending mulai dari bar pertama
            livePos = (fromStart ? 0.0 : std::fmod(heard, secs[i].bars * barLen())) - nudgeBeat; liveAt = e.clock.load(); liveSec = i; liveNext = -1;
            if (!fromStart) liveChase();
    }
    // Bunyikan not panjang yang seharusnya sedang berbunyi di posisi ini, supaya tidak hening
    void liveChase() {
        liveAcmp = e.acmp;
        for (auto& n : secs[liveSec].notes) {
            if (isPerc(n.track) || drumTrack(n.track) || acmpOff(n.track) || !audible(n.track) || n.start > livePos || n.start + n.len <= livePos + 0.1) continue;
            const auto m = faded(n, liveSec); const int k = liveKey(m);
            if (m.vel <= 0) continue;
            setup(m.track); e.cNote(m.track, k, m.vel / 127.0f); voices.push_back({ m.track, k, m.start + m.len, m, -1, ++voiceId });
        }
    }
    // section yang akan dituju (untuk lampu berkedip); -1 = tidak ada perpindahan
    int liveTarget() const {
        if (liveWant >= 0) return liveWant;   // baru ditekan, menunggu ketukan berikutnya
        if (liveNext >= 0) return liveNext;
        const int dest = secs[liveSec].dest;
        const int t = dest >= 2 ? dest - 2 : dest == 1 ? liveVar : liveSec >= 21 ? -1 : liveSec >= 8 && liveSec < 16 ? liveSec : liveVar;
        return t == liveSec ? -1 : t;
    }
    void liveSilence() { plusSec = -1; for (auto& v : voices) e.cNote(v.track, v.key, 0); voices.clear(); for (int t = 0; t < tracks; ++t) { e.flush(t); e.ctrlReset(t); } }
    // track "Inherit Chord" mengikuti chord tangan kiri dan TRANS
    int liveKey(const CNote& n) {
        if (strip(n.track)->cta.getSelectedId() != 2) return n.key;
        int key = n.key + e.trans;
        if (e.acmp) {
            const int base = root.getSelectedId() - 1, type = e.type;
            const bool bassTrack = isBass(n.track);
            // bass dan acc: sampai G# naik, A A# B turun
            auto reg = [base](int pc) { const int d = (pc - base + 12) % 12; return d > 8 ? d - 12 : d; };
            if ((type == 1 || type == 3) && (n.key - base + 120) % 12 == 4) --key;
            const int low = e.bassNote;
            const bool onBass = bassTrack && low >= 0 && (n.key - base + 120) % 12 == 0;   // akord on bass
            key += reg(onBass ? low : e.root.load());
        }
        return jlimit(0, 127, key);
    }
    bool isBass(int t) const { return t == 1 || strip(t)->name.getText().containsIgnoreCase("bass"); }
    void dropDone() {   // not yang Note Off-nya sudah lewat
        const int64 now = e.clock.load();
        voices.erase(std::remove_if(voices.begin(), voices.end(), [now](const Voice& v) { return v.offAt >= 0 && v.offAt <= now; }), voices.end());
    }
    // chord diganti: not yang belum berbunyi langsung pakai chord baru; bass yang sedang berbunyi ikut pindah
    void followChord() {
        const int now = e.root + 16 * e.type + 256 * (e.bassNote + 1) + 65536 * (e.trans + 12);
        if (now == chordSeen) return;
        chordSeen = now;
        for (auto& v : voices) {
            const int k = liveKey(v.src);
            if (k == v.key) continue;
            if (e.retune(v.id, k, true)) v.key = k;
            else if (isBass(v.track)) { e.cNote(v.track, v.key, 0); e.cNote(v.track, k, v.src.vel / 127.0f); e.retune(v.id, k, false); v.key = k; }
        }
    }
    void liveEvents(double from, double to, double limit) {   // limit: titik pindah / akhir section
        for (auto& c : secs[liveSec].events) if (c.start > from && c.start <= to && c.start < limit && !isPerc(c.track) && audible(c.track)) e.schedule(atBeat(c.start), Engine::dueCtl, c.track, c.type, (float) c.val);
        for (auto& n : secs[liveSec].notes)
            if (n.start > from && n.start <= to && n.start < limit && audible(n.track) && !acmpOff(n.track)) {
                const auto m = faded(n, liveSec); const int k = liveKey(m), id = ++voiceId; e.schedule(atBeat(m.start), Engine::dueOn, m.track, k, m.vel / 127.0f, id); voices.push_back({ m.track, k, m.start + m.len, m, -1, id });
            }
        if (plusSec >= 0) {   // not MIDI Plus dari section sebelumnya
            const double off = secs[plusSec].bars * barLen(), span = secs[plusSec].midiPlus * barLen();
            auto due = [&](double t) { return t > from && t <= to && t < limit && t >= -0.001 && t < span; };
            for (auto& c : secs[plusSec].events) if (due(c.start - off) && !isPerc(c.track) && audible(c.track)) e.schedule(atBeat(c.start - off), Engine::dueCtl, c.track, c.type, (float) c.val);
            for (auto n : secs[plusSec].notes) {
                n = faded(n, plusSec); n.start -= off;
                if (due(n.start) && audible(n.track) && !acmpOff(n.track)) {
                    const int k = liveKey(n), id = ++voiceId; e.schedule(atBeat(n.start), Engine::dueOn, n.track, k, n.vel / 127.0f, id); voices.push_back({ n.track, k, n.start + n.len, n, -1, id });
                }
            }
        }
        for (auto& v : voices) if (v.offAt < 0 && v.end <= to) { v.offAt = atBeat(v.end); e.schedule(v.offAt, Engine::dueOff, v.track, v.key, 0.0f, v.id); }
    }
    void liveRelease(int64 at) {   // lepas semua not tepat di titik pindah
        for (auto& v : voices) if (v.offAt < 0) { v.offAt = at; e.schedule(at, Engine::dueOff, v.track, v.key, 0.0f, v.id); }
        voices.erase(std::remove_if(voices.begin(), voices.end(), [this](const Voice& v) { return v.offAt <= e.clock.load(); }), voices.end()); for (int t = 0; t < tracks; ++t) e.schedule(at, Engine::dueReset, t, 0, 0.0f);
    }
    void liveEnter(int s, int64 at) { liveRelease(at); liveSec = s; liveNext = -1; plusSec = -1; livePos = -nudgeBeat; liveAt = at; }
    void position(int& bar, int& beat, int& total) const {
        const double b = barLen(), p = running ? jmax(0.0, livePos) : 0.0;
        total = jmax(1, (int) std::ceil(secs[liveSec].bars - 0.01));
        bar = jlimit(1, total, (int) (p / b) + 1); beat = (int) std::fmod(p, b) + 1;
    }
    // ACMP mati: di layar utama hanya track perkusi (Bypass) yang berbunyi; tombol mixer tidak diubah
    bool liveAcmp = false;
    bool drumTrack(int t) const { return strip(t)->cta.getSelectedId() == 1; }
    bool acmpOff(int t) const { return !e.acmp && !drumTrack(t); }
    void followAcmp() {
        if (liveAcmp == e.acmp) return;
        if (e.acmp) { liveChase(); return; }   // dinyalakan: not panjang langsung ikut berbunyi
        liveAcmp = false;
        const int64 at = e.clock.load() + lead();
        for (auto& v : voices) if (!drumTrack(v.track) && (v.offAt < 0 || v.offAt > at)) { v.offAt = at; e.schedule(at, Engine::dueOff, v.track, v.key, 0.0f, v.id); }
    }
    void liveTick() {
        if (!e.playing || isVisible()) {
            if (running) { running = false; liveSilence(); liveNext = -1; if (liveSec < 8 || liveSec > 15) liveSec = liveVar; }
            return;
        }
        const int64 now = e.clock.load(), target = now + lead();
        if (!running) { running = true; liveAcmp = e.acmp; liveEnter(liveSec, now); }
        if (liveWant >= 0 && e.clock.load() >= liveWhen) liveSwitch();
        dropDone(); followAcmp(); followChord();
        perBeat = samplesPerBeat(e.tempo);
        if (now - liveAt > (int64) e.sampleRate()) liveAt = now;
        for (int guard = 0; guard < 64 && liveAt < target; ++guard) {
            const double bar = barLen(), len = secs[liveSec].bars * bar;
            const double end = liveNext >= 0 ? jmin(len, jmax(1.0, std::ceil(livePos / bar)) * bar) : len;
            const double to = livePos + (double) (target - liveAt) / perBeat;
            base = liveAt; baseBeat = livePos;
            if (to < end) { liveEvents(livePos, to, end); livePos = to; liveAt = target; continue; }
            liveEvents(livePos, end, end);
            const int64 at = atBeat(end); const int dest = secs[liveSec].dest;
            const int left = liveSec; const bool full = end >= len - 0.001;   // section selesai utuh
            if (liveNext >= 0) liveEnter(liveNext, at);
            else if (dest >= 2) liveEnter(dest - 2, at);
            else if (dest == 1) liveEnter(liveVar, at);
            else if (liveSec >= 21) { liveRelease(at); liveSec = liveVar; running = false; e.stop(); return; }
            else liveEnter(liveSec >= 8 && liveSec < 16 ? liveSec : liveVar, at);
            if (full && left < numSec && secs[left].midiPlus > 0) plusSec = left;
        }
    }
    void layoutMixer() {
        for (int i = 0; i < strips.size(); ++i) strip(i)->setBounds(i * 214, 0, 210, 150);
        plus.setBounds(tracks * 214 + 4, 53, 44, 44); plus.setEnabled(tracks < maxTracks); minus.setBounds(tracks * 214 + 52, 53, 44, 44); minus.setEnabled(tracks > 1); mixer.setSize(tracks * 214 + 104, 150); pick(track); padView();
    }
    void mouseDown(const MouseEvent& ev) override { for (int i = 0; i < strips.size(); ++i) if (ev.eventComponent == &strip(i)->name) pick(i); }   // track pad dipilih otomatis
    void pick(int i) {
        if (i != track && !playing) e.cOff(track);
        if (i != track) clearSel();
        track = i; if (isShowing()) e.creatorTrack = i;
        if (i < padBase) lastTrack = i;
        for (int k = 0; k < padStrips.size(); ++k) padStrips[k]->name.setColour(Label::backgroundColourId, Colour(0xff1e88ff));
        for (int k = 0; k < strips.size(); ++k) strips[k]->name.setColour(Label::backgroundColourId, Colour(k == i ? 0xff1e88ff : 0xff333333));
        grid.repaint();
    }
    DrumSet kit[maxTracks][drumPieces + 1]; DrumSheet sheet;
    void applyKit(int t) { for (int i = 0; i <= drumPieces; ++i) e.setDrum(t, i, kit[t][i]); }
    void openDrum(int t) {
        pick(t);
        sheet.changed = [this, t](int i) { e.setDrum(t, i, kit[t][i]); };
        sheet.audition = [this, t](int key) {
            setup(t); e.wake(); e.cNote(t, key, 0.85f);
            Component::SafePointer<StyleCreator> safe(this);
            Timer::callAfterDelay(2500, [safe, t, key] { if (safe) safe->e.cNote(t, key, 0); });
        };
        sheet.open(kit[t], strip(t)->name.getText(), tp[t] != nullptr);
    }
    void efxMenu(int i) {
        PopupMenu m;
        m.addItem("Reverb", true, rev[i], [this, i] { strip(i)->revK.setValue(rev[i] ? 0 : 40); });
        m.addItem("Delay", true, dly[i], [this, i] { strip(i)->dlyK.setValue(dly[i] ? 0 : 40); });
        m.addItem("Tampilkan VST", tp[i] != nullptr, false, [this, i] { showVst(i); });
        m.showMenuAsync(PopupMenu::Options().withTargetComponent(strip(i)->efx));
    }
    void applyFx(int i) {
        if (!e.fx[i].own) e.cOff(i);
        e.setFx(i, rev[i], dly[i], (float) strip(i)->revK.getValue() / 100.0f, (float) strip(i)->dlyK.getValue() / 100.0f); setup(i);
        strip(i)->efx.setButtonText(rev[i] && dly[i] ? "REVERB + DELAY" : rev[i] ? "REVERB" : dly[i] ? "DELAY" : "ADD EFX");
    }
    std::unique_ptr<AudioPluginInstance> createVst(const String& path, const String& state, String& error) {
        const Stopwatch sw("VST style " + File(path).getFileNameWithoutExtension());
        if (descs.count(path) == 0) {
            PluginDescription d; if (describe(vst3, path, d)) descs[path] = d;
        }
        if (descs.count(path) == 0) return nullptr;
        AudioPluginFormatManager fm; fm.addFormat(new VST3PluginFormat());
        auto v = fm.createPluginInstance(descs[path], e.sampleRate(), e.block, error);
        if (v) {
            MemoryBlock m; if (state.isNotEmpty() && m.fromBase64Encoding(state)) v->setStateInformation(m.getData(), (int) m.getSize());
            v->setPlayHead(&e.head); v->prepareToPlay(e.sampleRate(), e.block);
        }
        return v;
    }
    void loadTrackVst(int i) {
        const int k = strip(i)->inst.getSelectedId() - 1000;
        if (!isPositiveAndBelow(k, vstPaths.size())) { dropVst(i); tried[i] = k + 1000; return; }
        const String path = vstPaths[k]; String error = "bukan VST3 instrumen";
        if (tp[i] && tpPath[i] == path && tpState[i] == vstState[i] && !showNew[i]) { tried[i] = k + 1000; return; }   // sudah terpasang
        dropVst(i); tried[i] = k + 1000;
        auto ready = spare.find(poolKey(path, vstState[i]));
        if (ready == spare.end() && vstState[i].isNotEmpty() && path.containsIgnoreCase("Addictive Drums")) {
            // pakai AD2 yang sudah ada di memori, cukup ganti pengaturannya
            const auto any = spare.lower_bound(path + "|");
            MemoryBlock m;
            if (any != spare.end() && any->first.startsWith(path + "|") && m.fromBase64Encoding(vstState[i])) {
                any->second->setStateInformation(m.getData(), (int) m.getSize()); ready = any;
            }
        }
        if (ready != spare.end()) { tp[i] = std::move(ready->second); spare.erase(ready); tp[i]->reset(); }   // tanpa load ulang
        else tp[i] = createVst(path, vstState[i], error);
        tpPath[i] = path;
        if (tp[i]) {
            e.setTrackVst(i, tp[i].get()); if (vstState[i].isEmpty()) grab(i); tpState[i] = vstState[i];
            if (showNew[i] && isShowing()) showVst(i); showNew[i] = false; }
        else AlertWindow::showMessageBoxAsync(MessageBoxIconType::WarningIcon, "VST", "Gagal memuat: " + error);
    }
    // ---- siapkan satu Addictive Drums 2 saat aplikasi dibuka ----
    void preloadDrum() {
        const Stopwatch sw("siapkan Addictive Drums");
        for (auto& path : vstPaths) if (path.containsIgnoreCase("Addictive Drums")) {
            const String key = poolKey(path, String()); String error;
            for (int i = 0; i < slots; ++i) if (tp[i] && tpPath[i] == path) return;   // sudah dimuat style
            if (spare.count(key) == 0) if (auto v = createVst(path, String(), error)) spare.emplace(key, std::move(v));
            if (report) report("Addictive Drums 2 siap");
            return;
        }
    }
    // ---- siapkan VST semua style saat aplikasi dibuka ----
    struct Wanted { String path, state; int count; };
    std::vector<Wanted> queue; size_t queuePos = 0; Ticker warm; std::function<void(const String&)> report;
    void preloadStyles(const File& folder) {
        std::map<String, Wanted> need;
        for (auto& f : folder.findChildFiles(File::findFiles, true, "*.vstyle")) {
            const auto x = parseXML(f); if (!x) continue;
            std::map<String, int> here;   // satu style bisa memakai VST yang sama di beberapa track
            for (auto* t : x->getChildWithTagNameIterator("TRACK")) {
                const String path = t->getStringAttribute("vst"), state = t->getStringAttribute("state");
                if (path.isEmpty() || state.isEmpty() || !vstPaths.contains(path)) continue;
                const String key = poolKey(path, state); const int n = ++here[key];
                auto& w = need[key]; if (w.path.isEmpty()) w = { path, state, 0 };
                w.count = jmax(w.count, n);
            }
        }
        queue.clear(); queuePos = 0;
        for (auto& it : need) for (int n = 0; n < it.second.count; ++n) queue.push_back({ it.second.path, it.second.state, n + 1 });
        if (queue.size() > (size_t) poolMax) queue.resize((size_t) poolMax);
        warm.f = [this] { warmNext(); };
        if (!queue.empty()) warm.startTimer(150);
    }
    void warmNext() {   // satu VST tiap giliran supaya layar tetap diperbarui
        if (queuePos >= queue.size()) { warm.stopTimer(); if (report) report("Semua VST style siap"); return; }
        const auto w = queue[queuePos++];
        const String key = poolKey(w.path, w.state);
        int have = (int) spare.count(key);
        for (int i = 0; i < slots; ++i) if (tp[i] && poolKey(tpPath[i], vstState[i]) == key) ++have;
        if (report) report("Menyiapkan VST style " + String((int) queuePos) + "/" + String((int) queue.size()) + ": " + File(w.path).getFileNameWithoutExtension());
        if (have >= w.count || (int) spare.size() >= poolMax) return;
        String error; if (auto v = createVst(w.path, w.state, error)) spare.emplace(key, std::move(v));
    }
    void setup(int i) {
        const int id = strip(i)->inst.getSelectedId();
        if (isVstId(id) && id != tried[i]) {   // dimuat setelah menu tertutup, sekali saja
            tried[i] = id; Component::SafePointer<StyleCreator> safe(this);
            MessageManager::callAsync([safe, i] { if (safe) safe->loadTrackVst(i); });
        } else if (! isVstId(id) && tp[i]) dropVst(i);
        e.cSetup(i, strip(i)->inst.getSelectedItemIndex(), (float) strip(i)->vol.getValue(), i == 0 || i == 7 || i >= padBase); }
    bool audible(int t) { if (t >= padBase) return !strip(t)->mute.getToggleState(); bool any = false; for (auto* s : strips) any = any || s->solo.getToggleState(); return !strip(t)->mute.getToggleState() && (!any || strip(t)->solo.getToggleState()); }
    void blip(int key, int vel) {
        const int t = track; setup(t); e.wake(); e.cNote(t, key, vel / 127.0f);
        Component::SafePointer<StyleCreator> safe(this);
        Timer::callAfterDelay(400, [safe, t, key] { if (safe) safe->e.cNote(t, key, 0); });
    }
    void setDraw(bool d) { drawMode = d; tool[0].setToggleState(!d, dontSendNotification); tool[1].setToggleState(d, dontSendNotification); }
    void focus(int i) {   // section aktif berganti, blok not tetap
        const bool changed = i != cur;
        if (changed) { recording.clear(); silence(); restart(0.0); }
        cur = i; if (i < numSec) lastSec = i;
        for (int k = 0; k < numSec; ++k) secB[k].setToggleState(k == i, dontSendNotification);
        for (int k = 0; k < numPads; ++k) padB[k].setToggleState(numSec + k == i, dontSendNotification);
        if (changed) { barBox.setText(barText(sec().bars), dontSendNotification); ruler.repaint(); grid.repaint(); }
    }
    void select(int i) {   // tombol section: pindah dan gulir ke section itu
        if (i != cur) clearSel();
        focus(i);
        if (i >= numSec) { const int t = padBase + i - numSec; pick(t); setup(t); }
        else if (track >= padBase) pick(lastTrack);
        padView(); fit();
        view.setViewPosition(roundToInt(secStart(cur) * ppb), view.getViewPositionY());
    }
    void fit() {
        barBox.setText(barText(sec().bars), dontSendNotification);
        grid.setSize(jmax(view.getMaximumVisibleWidth(), roundToInt(total() * ppb)), 128 * rowH); grid.repaint(); ruler.repaint();
    }
    void zoomTime(double value, int anchor) {   // zoom kiri-kanan, titik di bawah mouse tetap
        const double at = (view.getViewPositionX() + anchor) / ppb;
        ppb = jlimit(8.0, 800.0, value); zoom.setValue(ppb, dontSendNotification);
        fit();
        view.setViewPosition(roundToInt(at * ppb) - anchor, view.getViewPositionY());
    }
    static String barText(double v) { return v == std::floor(v) ? String((int) v) : String(v); }
    void setBars(int i, double v) {
        if (v > 0) secs[i].bars = jlimit(0.5, 9999.0, v);
        fit();
    }
    void copySection(int from, int to) {   // isi dan jumlah bar disalin; bisa dibatalkan dengan UNDO
        commit(); silence(); grid.drawing = grid.hit = -1; grid.resizing = 0; grid.moving.clear();
        secs[to].bars = secs[from].bars; secs[to].midiPlus = secs[from].midiPlus; secs[to].notes = secs[from].notes; secs[to].events = secs[from].events;
        if (to >= numSec) for (auto& c : secs[to].events) c.track = padBase + to - numSec;
        if (to >= numSec) for (auto& n : secs[to].notes) n.track = padBase + to - numSec;
        clearSel(); pos = 0; fit();
    }
    void headerMenu(int i) {
        PopupMenu m;
        m.addItem("Delete 1 bar (" + secName(i) + ")", secs[i].bars > 1.0, false, [this, i] { deleteBar(i); });
        m.showMenuAsync(PopupMenu::Options());
    }
    void deleteBar(int i) {   // buang 1 bar paling akhir beserta isinya; MIDI Plus ikut maju
        auto& c = secs[i];
        if (c.bars <= 1.0) return;
        commit(); silence(); grid.drawing = grid.hit = -1; grid.resizing = 0; grid.moving.clear();
        const double bl = barLen(), oldEnd = c.bars * bl, newEnd = oldEnd - bl;
        const bool plus = i < numSec && c.midiPlus > 0;
        auto gone = [=](double t) { return t >= newEnd - 0.001 && !(plus && t >= oldEnd - 0.001); };
        c.notes.erase(std::remove_if(c.notes.begin(), c.notes.end(), [&](const CNote& n) { return gone(n.start); }), c.notes.end());
        c.events.erase(std::remove_if(c.events.begin(), c.events.end(), [&](const CEvent& ev) { return gone(ev.start); }), c.events.end());
        for (auto& n : c.notes) {
            if (n.start < newEnd) n.len = jmin(n.len, newEnd - n.start);   // not yang melewati batas dipotong
            else if (plus) n.start -= bl;
        }
        if (plus) for (auto& ev : c.events) if (ev.start >= oldEnd - 0.001) ev.start -= bl;
        c.bars -= 1.0;
        clearSel(); pos = 0; fit(); commit();
    }
    void sectionMenu(int i) {
        PopupMenu bar, mp, to, dest, copy, m;
        auto chooseBars = [this, i](double v) { setBars(i, v); };
        const double now = secs[i].bars;
        bar.addItem("Kurangi 0,5", now > 0.5, false, [=] { chooseBars(now - 0.5); });
        bar.addSeparator();
        for (double v : { 0.5, 1.0, 1.5, 2.0, 2.5, 3.0, 4.0, 8.0, 16.0, 32.0, 64.0, 100.0, 999.0 }) bar.addItem("Tambah " + String(v) + " bar", [=] { chooseBars(now + v); });
        for (int v = 0; v <= 4; ++v) mp.addItem(v == 0 ? String("Off") : String(v) + " bar", true, secs[i].midiPlus == v, [this, i, v] { silence(); secs[i].midiPlus = v; fit(); });
        auto go = [this, i](int d) { secs[i].dest = d; };
        for (int k = 0; k < numSec; ++k) if (k != i) to.addItem(secName(k), true, secs[i].dest == k + 2, [=] { go(k + 2); });
        dest.addItem("None", true, secs[i].dest == 0, [=] { go(0); });
        dest.addItem("Previous Playing", true, secs[i].dest == 1, [=] { go(1); });
        dest.addSubMenu("To Section", to);
        if (i < 8 || (i >= 16 && i < numSec)) {
            for (int k = 0; k < 2; ++k) {
                PopupMenu::Item it(k == 0 ? "First bar" : "On bar"); it.itemID = 9001 + k;
                it.customComponent = new CheckItem(it.text, secs[i].onBar == (k == 1));
                it.action = [this, i, k] { secs[i].onBar = k == 1; };
                m.addItem(std::move(it));
            }
            m.addSeparator();
        }
        m.addSubMenu("Bar (" + String(now) + ")", bar);
        if (i < numSec) { m.addSubMenu("MIDI Plus", mp); m.addSubMenu("Tujuan", dest); }
        for (int k = i < numSec ? 0 : numSec; k < (i < numSec ? numSec : numAll); ++k) if (k != i) copy.addItem(secName(k) + " (" + barText(secs[k].bars) + " bar)", !secs[k].notes.empty(), false, [this, i, k] { copySection(k, i); });
        m.addSubMenu("Copy dari", copy);
        if (i >= numSec && padItems) padItems(m, i - numSec);
        m.showMenuAsync(PopupMenu::Options().withTargetComponent(i < numSec ? secB[i] : padB[i - numSec]));
    }
    void importMidi(const File& file, double at) {
        FileInputStream in(file); MidiFile mf;
        if (!in.openedOk() || !mf.readFrom(in) || mf.getTimeFormat() <= 0) return;
        const double tpq = mf.getTimeFormat(); double end = 0;
        for (auto& n : sec().notes) n.sel = false;
        for (int t = 0; t < mf.getNumTracks(); ++t) {
            MidiMessageSequence q(*mf.getTrack(t)); q.updateMatchedPairs();
            for (auto* ev : q) if (ev->message.isNoteOn()) {
                const double start = at + ev->message.getTimeStamp() / tpq;
                const double len = ev->noteOffObject ? (ev->noteOffObject->message.getTimeStamp() - ev->message.getTimeStamp()) / tpq : 0.25;
                sec().notes.push_back({ track, ev->message.getNoteNumber(), start, jmax(0.03125, len), true, jlimit(1, 127, (int) ev->message.getVelocity()) });
                end = jmax(end, start + len);
            }
        }
        if (end > length()) sec().bars = std::ceil(end / barLen() - 0.01) - (cur < numSec ? sec().midiPlus : 0);
        fit();
    }
    void copySel() {
        std::vector<CNote> picked; std::vector<int> at; int first = -1;
        for (int s = 0; s < numAll; ++s) for (auto& n : secs[s].notes) if (n.sel) {
            if (first < 0) first = s;
            picked.push_back(n); at.push_back(s - first);
        }
        if (picked.empty()) return;
        clip = std::move(picked); clipAt = std::move(at);
        SystemClipboard::copyTextToClipboard("V Arranger: not");   // menggantikan file yang disalin sebelumnya
    }
    // file .mid yang disalin di Explorer (Ctrl+C), atau alamat filenya berupa teks
    static File midiDataOnClipboard() {
        MemoryBlock found;
       #if JUCE_WINDOWS
        if (OpenClipboard(nullptr)) {
            for (unsigned int f = EnumClipboardFormats(0); f != 0 && found.isEmpty(); f = EnumClipboardFormats(f)) {
                if (f != 11 && f < 0xC000) continue;   // hanya RIFF dan format buatan aplikasi
                if (void* h = GetClipboardData(f))
                    if (auto* d = static_cast<const char*>(GlobalLock(h))) {
                        const size_t size = GlobalSize(h);
                        for (size_t i = 0; i + 14 <= size; ++i)
                            if (std::memcmp(d + i, "MThd", 4) == 0) { found.append(d + i, size - i); break; }
                        GlobalUnlock(h);
                    }
            }
            CloseClipboard();
        }
       #endif
        if (found.isEmpty()) return {};
        const auto f = File::getSpecialLocation(File::tempDirectory).getChildFile("VArrangerClip.mid");
        return f.replaceWithData(found.getData(), found.getSize()) ? f : File();
    }
    static File midiOnClipboard() {
        if (const auto raw = midiDataOnClipboard(); raw.existsAsFile()) return raw;
        String text = SystemClipboard::getTextFromClipboard().trim();
       #if JUCE_WINDOWS
        if (text.isEmpty()) {
            ChildProcess c;
            if (c.start(StringArray { "powershell", "-NoProfile", "-WindowStyle", "Hidden", "-Command",
                    "[Console]::OutputEncoding=[Text.Encoding]::UTF8; Get-Clipboard -Format FileDropList | ForEach-Object { $_.FullName }" })
                && c.waitForProcessToFinish(5000)) text = c.readAllProcessOutput().trim();
        }
       #endif
        text = text.upToFirstOccurrenceOf("\n", false, false).trim().unquoted();
        if (!File::isAbsolutePath(text)) return {};
        const File f(text);
        return f.existsAsFile() && f.hasFileExtension("mid;midi") ? f : File();
    }
    static String clipboardInfo() {   // daftar format yang ada di clipboard, untuk mencari sebab gagal paste
        StringArray names;
       #if JUCE_WINDOWS
        if (OpenClipboard(nullptr)) {
            for (unsigned int f = EnumClipboardFormats(0); f != 0; f = EnumClipboardFormats(f)) {
                char n[128] {};
                names.add(GetClipboardFormatNameA(f, n, 127) > 0 ? String(n) : "format " + String((int) f));
            }
            CloseClipboard();
        }
       #endif
        return names.isEmpty() ? String("(kosong)") : names.joinIntoString("\n");
    }
    void paste(double at) {
        if (const File f = midiOnClipboard(); f.existsAsFile()) { importMidi(f, at); return; }
        if (clip.empty() || SystemClipboard::getTextFromClipboard() != "V Arranger: not") {   // clipboard berisi hal lain
            AlertWindow::showMessageBoxAsync(MessageBoxIconType::InfoIcon, "Paste",
                "Tidak ada data MIDI yang bisa dibaca di clipboard Windows.\n\nIsi clipboard saat ini:\n" + clipboardInfo());
            return;
        }
        double first = 1.0e9; for (size_t i = 0; i < clip.size(); ++i) if (clipAt[i] == 0) first = jmin(first, clip[i].start);
        clearSel();
        for (size_t i = 0; i < clip.size(); ++i) {
            const int s = cur + clipAt[i];
            if (clipAt[i] != 0 && s >= numSec) continue;
            auto n = clip[i];
            if (clipAt[i] == 0) n.start += at - first;   // section berikutnya memakai posisi aslinya
            n.track = track; n.sel = true; secs[s].notes.push_back(n);
            const double end = n.start + n.len;
            if (end > barsAll(s) * barLen()) secs[s].bars = std::ceil(end / barLen() - 0.01) - (s < numSec ? secs[s].midiPlus : 0);
        }
        fit();
    }
    void deleteSel() {
        grid.drawing = grid.hit = -1; grid.resizing = 0; grid.moving.clear();
        for (auto& s : secs) s.notes.erase(std::remove_if(s.notes.begin(), s.notes.end(), [](const CNote& n) { return n.sel; }), s.notes.end());
        silence(); grid.repaint();
    }
    void seek(double beat) {   // loncat ke garis grid yang diklik
        const double q = snapLen();
        const double p = jlimit(0.0, jmax(0.0, length() - q), std::floor(beat / q) * q);
        if (playing) { silence(); recording.clear(); restart(p); e.head.ppq = p; }
        pos = p; grid.repaint(); ruler.repaint();
    }
    void clearSel() { for (auto& s : secs) for (auto& n : s.notes) n.sel = false; }
    void syncVel() {   // panel menampilkan velocity not yang diblok
        int v = newVel;
        for (auto& s : secs) for (auto& n : s.notes) if (n.sel) { v = n.vel; break; }
        velBox.setValue(v, dontSendNotification);
    }
    static File styleRoot() { return docs().getChildFile("V Arranger/Style"); }
    File targetDir() const { return saveDir == File() ? styleRoot() : saveDir; }
    static Array<File> foldersIn(const File& d) { auto a = d.findChildFiles(File::findDirectories, false); a.sort(); return a; }
    void placeIn(const File& dir) {   // simpan style ke folder terpilih
        if (!dir.createDirectory()) return;
        if (current.existsAsFile() && current.getParentDirectory() != dir) {
            const auto to = dir.getChildFile(current.getFileName()).getNonexistentSibling();
            if (current.moveFileTo(to)) current = to; else current = File();
        }
        saveDir = dir; saveStyle();
    }
    void folderMenu() {
        styleRoot().createDirectory();
        PopupMenu m; const File now = targetDir();
        m.addSectionHeader("Simpan style ke folder:");
        m.addItem("Style (utama)", true, now == styleRoot(), [this] { placeIn(styleRoot()); });
        for (const auto& cat : foldersIn(styleRoot())) {
            PopupMenu sub;
            sub.addItem("Langsung di " + cat.getFileName(), true, now == cat, [this, cat] { placeIn(cat); });
            for (const auto& d : foldersIn(cat)) sub.addItem(d.getFileName(), true, now == d, [this, d] { placeIn(d); });
            m.addSubMenu(cat.getFileName(), sub, true, nullptr, now == cat || now.isAChildOf(cat));
        }
        m.addItem("Folder lain...", [this] {
            chooser = std::make_unique<FileChooser>("Pilih folder tujuan", targetDir());
            chooser->launchAsync(FileBrowserComponent::openMode | FileBrowserComponent::canSelectDirectories, [this](const FileChooser& c) {
                if (c.getResult().isDirectory()) placeIn(c.getResult()); }); });
        m.addSeparator();
        m.addItem("Buka folder di Explorer", [this] { if (current.existsAsFile()) current.revealToUser(); else { targetDir().createDirectory(); targetDir().revealToUser(); } });
        m.showMenuAsync(PopupMenu::Options().withTargetComponent(toFolder));
    }
    void selectAll() {   // semua not track ini di SELURUH section (PAD berdiri sendiri)
        clearSel();
        for (int i = 0; i < numAll; ++i) if (cur >= numSec ? i == cur : i < numSec) for (auto& n : secs[i].notes) n.sel = n.track == track;
        grid.repaint();
    }
    void editMenu(double at) {   // klik kanan
        PopupMenu m, up, down, semi, trans; const double to = std::floor(at / snapLen()) * snapLen();
        const bool any = anySel();
        m.addItem("Select All", [this] { selectAll(); });
        m.addItem("Copy", any, false, [this] { copySel(); });
        m.addItem("Paste", [this, to] { paste(to); });
        m.addItem("Delete", any, false, [this] { deleteSel(); });
        for (int v = 1; v <= 12; ++v) { up.addItem(String(v), [this, v] { transpose(v); }); down.addItem(String(v), [this, v] { transpose(-v); }); }
        semi.addSubMenu("Up", up); semi.addSubMenu("Down", down); trans.addSubMenu("Semitone", semi);
        PopupMenu octave, octUp, octDown;
        for (int v = 1; v <= 3; ++v) { octUp.addItem(String(v), [this, v] { transpose(12 * v); }); octDown.addItem(String(v), [this, v] { transpose(-12 * v); }); }
        octave.addSubMenu("Up", octUp); octave.addSubMenu("Down", octDown); trans.addSubMenu("Octave", octave);
        m.addSeparator(); m.addSubMenu("Transpose", trans);
        m.addItem("Hapus pitch bend / mod / sustain", [this] { auto& v = sec().events; v.erase(std::remove_if(v.begin(), v.end(), [this](const CEvent& c) { return c.track == track; }), v.end()); silence(); });
        m.showMenuAsync({});
    }
    bool keyPressed(const KeyPress& k) override {   // tombol arah: geser not yang diblok
        const int c = k.getKeyCode();
        if (k == KeyPress('z', ModifierKeys::commandModifier, 0)) { undo(); return true; }
        if (k == KeyPress('c', ModifierKeys::commandModifier, 0)) { copySel(); return true; }
        if (k == KeyPress('a', ModifierKeys::commandModifier, 0)) { selectAll(); return true; }
        if (k == KeyPress('v', ModifierKeys::commandModifier, 0)) { paste(pos); return true; }   // di garis merah
        if (c == KeyPress::spaceKey) { if (playing) stopPlay(); else tool[4].onClick(); return true; }
        if ((c == 'R' || c == 'r') && !k.getModifiers().isCommandDown() && !k.getModifiers().isAltDown()) { tool[3].setToggleState(!tool[3].getToggleState(), dontSendNotification); return true; }
        if (c == KeyPress::backspaceKey || c == KeyPress::deleteKey) { deleteSel(); return true; }
        const int dx = c == KeyPress::leftKey ? -1 : c == KeyPress::rightKey ? 1 : 0;
        int dy = c == KeyPress::upKey ? 1 : c == KeyPress::downKey ? -1 : 0;
        if (dx == 0 && dy == 0) return false;
        double first = 1.0e9; int low = 127, high = 0;
        for (auto& s : secs) for (auto& n : s.notes) if (n.sel) { first = jmin(first, n.start); low = jmin(low, n.key); high = jmax(high, n.key); }
        if (first >= 1.0e9) return true;
        const double move = jmax(-first, dx * snapLen());   // bentuk blok tetap saat mentok di tepi
        dy = jlimit(-low, 127 - high, dy);
        silence();
        int heard = -1, vel = 100;
        for (auto& s : secs) for (auto& n : s.notes) if (n.sel) { n.start += move; n.key += dy; if (heard < 0) { heard = n.key; vel = n.vel; } }
        if (dy != 0 && !playing) blip(heard, vel);
        grid.repaint();
        return true;
    }
    void transpose(int by) {   // not yang dipilih; jika tidak ada, semua not di track ini
        const bool any = anySel();
        silence();
        for (int s = 0; s < numAll; ++s) for (auto& n : secs[s].notes) if (any ? n.sel : s == cur && n.track == track) n.key = jlimit(0, 127, n.key + by);
        grid.repaint();
    }
    void silence() { kb.allNotesOff(2); for (int t = 0; t < slots; ++t) e.cOff(t); }
    // not dijadwalkan sedikit di depan; thread audio yang menentukan waktu tepatnya
    static constexpr double nudgeBeat = 1.0e-6;
    double cursor = 0.0, baseBeat = 0.0, perBeat = 1.0; int64 sched = 0, base = 0; bool looped = false;
    int64 lead() const { return (int64) (0.06 * e.sampleRate()); }
    double samplesPerBeat(double bpm) const { return e.sampleRate() * 60.0 / jmax(1.0, bpm); }
    int64 atBeat(double b) const { return base + (int64) std::llround((b - baseBeat) * perBeat); }
    void restart(double from) { tail = -1; cursor = from - nudgeBeat; sched = e.clock.load(); pos = from; looped = false; }
    void stopPlay() { stopTimer(); if (!playing) pos = 0; playing = false; recording.clear(); silence(); grid.repaint(); ruler.repaint(); }
    int tail = -1;   // section asal yang MIDI Plus-nya sedang dimainkan di section tujuan
    bool follows() const { return cur < numSec && secs[cur].midiPlus > 0 && secs[cur].dest > 0 && !tool[3].getToggleState(); }   // saat REC tetap di section ini
    double playLen() { return cur < numSec ? secs[cur].bars * barLen() : length(); }   // section: loop sepanjang bar-nya
    bool isEnding() const { return cur >= 21 && cur < numSec; }
    void goTail() {   // pindah ke section tujuan tanpa memutus play
        const int from = cur, to = secs[from].dest >= 2 ? secs[from].dest - 2 : liveVar;
        clearSel(); grid.drawing = grid.hit = -1; grid.resizing = 0; grid.moving.clear(); recording.clear(); kb.allNotesOff(2);
        cur = lastSec = to; tail = from;
        for (int k = 0; k < numSec; ++k) secB[k].setToggleState(k == to, dontSendNotification);
        for (int k = 0; k < numPads; ++k) padB[k].setToggleState(false, dontSendNotification);
        fit(); view.setViewPosition(roundToInt(secStart(cur) * ppb), view.getViewPositionY());
    }
    void advanceTail(double from, double to) {
        const double off = secs[tail].bars * barLen(), span = secs[tail].midiPlus * barLen();
        for (auto& c : secs[tail].events) { const double t = c.start - off;
            if (t >= 0 && t < span && t > from && t <= to && !isPerc(c.track) && audible(c.track)) e.schedule(atBeat(t), Engine::dueCtl, c.track, c.type, (float) c.val); }
        for (auto& n : secs[tail].notes) {
            const double t = n.start - off;
            if (t < -0.001 || t >= span || !audible(n.track)) continue;
            if (t > from && t <= to) e.schedule(atBeat(t), Engine::dueOn, n.track, n.key, faded(n, tail).vel / 127.0f);
            const double end = jmin(span, t + n.len);
            if (end > from && end <= to) e.schedule(atBeat(end), Engine::dueOff, n.track, n.key, 0.0f);
        }
    }
    void advance(double from, double to) {
        const double len = playLen();
        if (tail >= 0) advanceTail(from, to);
        for (auto& c : sec().events) if (c.start > from && c.start <= to && c.start < len && !isPerc(c.track) && audible(c.track)) e.schedule(atBeat(c.start), Engine::dueCtl, c.track, c.type, (float) c.val);
        for (auto& n : sec().notes) {
            if (n.start >= len) continue;
            if (n.start > from && n.start <= to && audible(n.track)) { e.schedule(atBeat(n.start), Engine::dueOn, n.track, n.key, faded(n, cur).vel / 127.0f); if (n.track == track) kb.noteOn(2, n.key, n.vel / 127.0f); }
            const double end = jmin(len, n.start + n.len);
            if (end > from && end <= to) { e.schedule(atBeat(end), Engine::dueOff, n.track, n.key, 0.0f); if (n.track == track) kb.noteOff(2, n.key, 0.0f); }
        }
        if (tool[2].getToggleState())
            for (double b = std::floor(from) + 1.0; b <= to && b < len; b += 1.0)
                e.schedule(atBeat(b), Engine::dueOn, maxTracks, std::fmod(b, barLen()) < 0.01 ? 76 : 77, 0.9f);
    }
    void timerCallback() override {
        const int64 now = e.clock.load(), target = now + lead();
        double len = playLen(); perBeat = samplesPerBeat(tempo.getValue());
        if (now - sched > (int64) e.sampleRate()) sched = now;
        for (int guard = 0; guard < 64 && sched < target; ++guard) {
            const double to = cursor + (double) (target - sched) / perBeat;
            base = sched; baseBeat = cursor;
            if (isEnding()) { advance(cursor, jmin(to, len)); cursor = to; sched = target; }   // Ending: sekali saja
            else if (to < len) { advance(cursor, to); cursor = to; sched = target; }
            else {   // loop: sisa waktu diteruskan, tidak dibuang
                advance(cursor, len); sched = atBeat(len);
                if (cur >= numSec) e.schedule(sched, Engine::dueReset, padBase + cur - numSec, 0, 0.0f);
                else for (int t = 0; t < tracks; ++t) e.schedule(sched, Engine::dueReset, t, 0, 0.0f);
                cursor = -nudgeBeat; looped = true; tail = -1;
                if (cur < numSec && secs[cur].midiPlus > 0) tail = cur;   // MIDI Plus berbunyi di atas bar 1 putaran berikutnya
                len = playLen();
            }
        }
        double heard = cursor - (double) (sched - now) / perBeat;   // posisi yang sedang terdengar
        if (heard < 0.0) heard = looped ? heard + len : 0.0;
        pos = jlimit(0.0, len, heard);
        if (isEnding() && heard >= len) { stopPlay(); pos = 0; }
        grid.repaint(); ruler.repaint();
    }
    void handleNoteOn(MidiKeyboardState*, int ch, int key, float vel) override {
        if (ch == 2) return;   // hanya tampilan saat playback
        if (ch != 3) e.cNote(track, key, vel);
        if (playing && tool[3].getToggleState()) { recording[key] = pos; recVel[key] = jlimit(1, 127, roundToInt(vel * 127.0f)); }
    }
    void handleNoteOff(MidiKeyboardState*, int ch, int key, float) override {
        if (ch == 2) return;
        if (ch != 3) e.cNote(track, key, 0);
        const auto it = recording.find(key);
        if (it == recording.end()) return;
        sec().notes.push_back({ track, key, it->second, jmax(0.125, (pos >= it->second ? pos : length()) - it->second), false, recVel[key] });
        recording.erase(it); grid.repaint();
    }
    void setPicture(const File& f) { pictureFile = f; picture.setImage(ImageFileFormat::loadFrom(f)); preview.setButtonText(f.existsAsFile() ? String() : String("PREVIEW")); }
    std::unique_ptr<XmlElement> makeXml() {
        auto xp = std::make_unique<XmlElement>("STYLE"); auto& x = *xp;
        x.setAttribute("title", title.getText());
        x.setAttribute("tempo", tempo.getValue()); x.setAttribute("meter", meter.getSelectedId()); x.setAttribute("root", root.getSelectedId());
        x.setAttribute("picture", pictureFile.getFullPathName()); x.setAttribute("tracks", tracks);
        for (auto* s : strips) { auto* t = x.createNewChildElement("TRACK"); t->setAttribute("name", s->name.getText()); t->setAttribute("inst", s->inst.getSelectedId()); t->setAttribute("cta", s->cta.getSelectedId()); t->setAttribute("vol", s->vol.getValue());
            const int i = strips.indexOf(s), k = s->inst.getSelectedId() - 1000;
            t->setAttribute("revAmt", s->revK.getValue()); t->setAttribute("dlyAmt", s->dlyK.getValue()); t->setAttribute("rev", rev[i]); t->setAttribute("dly", dly[i]);
            if (isPositiveAndBelow(k, vstPaths.size())) { t->setAttribute("vst", vstPaths[k]); t->setAttribute("state", vstState[i]); }
            for (int q = 0; q <= drumPieces; ++q) if (const auto& d = kit[i][q]; !d.plain()) { auto* x2 = t->createNewChildElement("DRUM"); x2->setAttribute("p", q);
                x2->setAttribute("vol", d.vol); x2->setAttribute("low", d.low); x2->setAttribute("mid", d.mid); x2->setAttribute("high", d.high); x2->setAttribute("len", d.len); } }
        for (int i = 0; i < numSec; ++i) {
            auto* c = x.createNewChildElement("SECTION"); c->setAttribute("bars", secs[i].bars); c->setAttribute("plus", secs[i].midiPlus); c->setAttribute("dest", secs[i].dest); c->setAttribute("onbar", secs[i].onBar); String fs; for (auto& f : secs[i].fade) { fs << f.first; for (double v : f.second) fs << " " << v; fs << ";"; } c->setAttribute("fade", fs);
            for (auto& n : secs[i].notes) { auto* k = c->createNewChildElement("N"); k->setAttribute("t", n.track); k->setAttribute("k", n.key); k->setAttribute("s", n.start); k->setAttribute("l", n.len); k->setAttribute("v", n.vel); }
            for (auto& ev : secs[i].events) { auto* k = c->createNewChildElement("E"); k->setAttribute("t", ev.track); k->setAttribute("y", ev.type); k->setAttribute("s", ev.start); k->setAttribute("v", ev.val); }
        }
        return xp;
    }
    static File padFile() { return File::getSpecialLocation(File::userDocumentsDirectory).getChildFile("V Arranger/Instrument/Pads.xml"); }
    bool hasPads() const { for (int p = 0; p < numPads; ++p) if (!secs[numSec + p].notes.empty()) return true; return false; }
    void savePads() {
        if (!padFile().existsAsFile() && !hasPads()) return;
        XmlElement x("PADS");
        for (int p = 0; p < numPads; ++p) {
            const int t = padBase + p, k = strip(t)->inst.getSelectedId() - 1000; auto* c = x.createNewChildElement("P");
            c->setAttribute("bars", secs[numSec + p].bars); c->setAttribute("inst", strip(t)->inst.getSelectedId()); c->setAttribute("vol", strip(t)->vol.getValue());
            c->setAttribute("rev", strip(t)->revK.getValue()); c->setAttribute("dly", strip(t)->dlyK.getValue());
            if (isPositiveAndBelow(k, vstPaths.size())) { c->setAttribute("vst", vstPaths[k]); c->setAttribute("state", vstState[t]); }
            for (auto& n : secs[numSec + p].notes) { auto* e2 = c->createNewChildElement("N"); e2->setAttribute("k", n.key); e2->setAttribute("s", n.start); e2->setAttribute("l", n.len); e2->setAttribute("v", n.vel); }
            for (auto& ev : secs[numSec + p].events) { auto* e2 = c->createNewChildElement("E"); e2->setAttribute("y", ev.type); e2->setAttribute("s", ev.start); e2->setAttribute("v", ev.val); }
        }
        const auto text = x.toString();
        if (text != lastPads) { padFile().getParentDirectory().createDirectory(); if (x.writeTo(padFile())) lastPads = text; }
    }
    void loadPads() {
        const auto x = parseXML(padFile()); if (!x) return;
        int p = 0;
        for (auto* c : x->getChildIterator()) {
            if (p >= numPads) break;
            const int t = padBase + p; auto* st = strip(t); auto& d = secs[numSec + p++];
            d.bars = jlimit(0.5, 9999.0, c->getDoubleAttribute("bars", 1)); d.notes.clear(); d.events.clear();
            st->inst.setSelectedId(c->getIntAttribute("inst"), dontSendNotification);
            const int k = vstPaths.indexOf(c->getStringAttribute("vst"));
            if (k >= 0) st->inst.setSelectedId(1000 + k, dontSendNotification);
            vstState[t] = c->getStringAttribute("state"); st->vol.setValue(c->getDoubleAttribute("vol"), dontSendNotification);
            st->db.setText(String(roundToInt(st->vol.getValue())) + " dB", dontSendNotification);
            st->revK.setValue(c->getDoubleAttribute("rev"), dontSendNotification); st->dlyK.setValue(c->getDoubleAttribute("dly"), dontSendNotification);
            rev[t] = st->revK.getValue() > 0; dly[t] = st->dlyK.getValue() > 0;
            for (auto* n : c->getChildIterator()) if (n->hasTagName("E")) d.events.push_back({ t, n->getIntAttribute("y"), n->getDoubleAttribute("s"), n->getIntAttribute("v") });
            else d.notes.push_back({ t, jlimit(0, 127, n->getIntAttribute("k")), n->getDoubleAttribute("s"), n->getDoubleAttribute("l"), false, jlimit(1, 127, n->getIntAttribute("v", 100)) });
            if (rev[t] || dly[t]) applyFx(t); else if (!d.notes.empty()) setup(t);
        }
    }
    void setupPads() { for (int p = 0; p < numPads; ++p) setup(padBase + p); }
    bool autoSave() {
        savePads();
        const auto x = makeXml(); const auto text = x->toString();
        if (text == lastXml) return true;
        const auto dir = targetDir(); dir.createDirectory();
        const auto name = File::createLegalFileName(title.getText());
        if (current == File() || !current.getFileName().startsWith(name)) current = dir.getChildFile(name + ".vstyle").getNonexistentSibling();
        if (!x->writeTo(current)) return false;
        lastXml = text; return true;
    }
    void saveStyle() {
        grabAll(); lastXml.clear(); const bool ok = autoSave();
        AlertWindow::showMessageBoxAsync(MessageBoxIconType::InfoIcon, "Simpan", ok ? "Tersimpan: " + current.getFullPathName() : String("Gagal menyimpan"));
    }
    void openStyle() {
        chooser = std::make_unique<FileChooser>("Buka style", targetDir(), "*.vstyle");
        chooser->launchAsync(FileBrowserComponent::openMode | FileBrowserComponent::canSelectFiles, [this](const FileChooser& c) { loadStyle(c.getResult()); });
    }
    void askRemoveTrack() {   // hapus track yang sedang dipilih
        if (tracks <= 1 || track >= tracks) return;
        Component::SafePointer<StyleCreator> safe(this); const int k = track;
        AlertWindow::showAsync(MessageBoxOptions::makeOptionsOkCancel(MessageBoxIconType::QuestionIcon, "Hapus track", "Hapus " + strip(k)->name.getText() + " beserta isinya di semua section?", "Hapus", "Batal", this),
            [safe, k](int ok) { if (safe && ok == 1) safe->removeTrack(k); });
    }
    void removeTrack(int k) {
        stopPlay(); grabAll(); auto x = makeXml();
        int i = 0; for (auto* t : x->getChildWithTagNameIterator("TRACK")) if (i++ == k) { x->removeChildElement(t, true); break; }
        x->setAttribute("tracks", tracks - 1);
        for (auto* c : x->getChildWithTagNameIterator("SECTION"))
            for (int j = c->getNumChildElements(); --j >= 0;) {
                auto* n = c->getChildElement(j); const int t = n->getIntAttribute("t");
                if (t == k) c->removeChildElement(n, true); else if (t > k) n->setAttribute("t", t - 1);
            }
        TemporaryFile temp(".vstyle"); if (!x->writeTo(temp.getFile())) return;
        const File old = current, dir = saveDir; const String name = title.getText();
        loadStyle(temp.getFile());
        current = old; saveDir = dir; title.setText(name, dontSendNotification); lastXml.clear();
    }
    void loadStyle(const File& file) {
        const Stopwatch sw("style " + file.getFileName());
            const auto x = parseXML(file);
            if (!x || !x->hasTagName("STYLE")) return;
            stopPlay(); for (int i = 0; i < maxTracks; ++i) if (dirty[i]) grab(i);
            autoSave(); for (int i = 0; i < maxTracks; ++i) dropVst(i); for (int i = 0; i < maxTracks; ++i) { vstState[i].clear(); showNew[i] = false; } const bool importPads = !padFile().existsAsFile() && !hasPads(); title.setText(file.getFileNameWithoutExtension(), dontSendNotification);
            tempo.setValue(x->getDoubleAttribute("tempo", 110)); meter.setSelectedId(x->getIntAttribute("meter", 3)); root.setSelectedId(x->getIntAttribute("root", 1));
            setPicture(File::isAbsolutePath(x->getStringAttribute("picture")) ? File(x->getStringAttribute("picture")) : File());
            const int wanted = jlimit(1, (int) maxTracks, x->getIntAttribute("tracks", 8));
            if (track >= wanted && track < padBase) pick(0);
            while (tracks > wanted) { --tracks; dropVst(tracks); vstState[tracks].clear(); rev[tracks] = dly[tracks] = false; strips.removeLast(); }
            lastTrack = jmin(lastTrack, wanted - 1);
            while (tracks < jmin((int) maxTracks, x->getIntAttribute("tracks", 8))) { addStrip(tracks); ++tracks; }
            int t = 0, i = 0;
            sheet.setVisible(false); for (auto& row : kit) for (auto& d : row) d = {};
            int k2 = 0;
            for (auto* tr : x->getChildWithTagNameIterator("TRACK")) {
                if (k2 >= maxTracks) break;
                for (auto* d : tr->getChildWithTagNameIterator("DRUM")) if (const int q = d->getIntAttribute("p", -1); q >= 0 && q <= drumPieces)
                    kit[k2][q] = { (float) d->getDoubleAttribute("vol"), (float) d->getDoubleAttribute("low"), (float) d->getDoubleAttribute("mid"), (float) d->getDoubleAttribute("high"), (float) d->getDoubleAttribute("len") };
                ++k2;
            }
            for (int q = 0; q < maxTracks; ++q) applyKit(q);
            for (auto* el : x->getChildIterator()) {
                if (el->hasTagName("TRACK") && t < tracks) {
                    auto* s = strips[t]; s->name.setText(el->getStringAttribute("name"), dontSendNotification); s->inst.setSelectedId(el->getIntAttribute("inst"), dontSendNotification);
                    s->cta.setSelectedId(el->getIntAttribute("cta", 1)); s->vol.setValue(el->getDoubleAttribute("vol"));
                    const int k = vstPaths.indexOf(el->getStringAttribute("vst"));
                    if (k >= 0) s->inst.setSelectedId(1000 + k, dontSendNotification);
                    dropVst(t); vstState[t] = el->getStringAttribute("state");
                    rev[t] = el->getBoolAttribute("rev"); dly[t] = el->getBoolAttribute("dly");
                    s->revK.setValue(rev[t] ? el->getDoubleAttribute("revAmt", 50) : 0.0, dontSendNotification);
                    s->dlyK.setValue(dly[t] ? el->getDoubleAttribute("dlyAmt", 50) : 0.0, dontSendNotification); s->repaint(); applyFx(t++);
                } else if (importPads && el->hasTagName("PAD")) {   // pindahkan pad lama sekali saja
                    const int p = el->getIntAttribute("p"), from = el->getIntAttribute("t");
                    if (!isPositiveAndBelow(p, (int) numPads)) continue;
                    if (secs[numSec + p].notes.empty() && isPositiveAndBelow(from, tracks)) {
                        padStrips[p]->inst.setSelectedId(strips[from]->inst.getSelectedId(), dontSendNotification);
                        padStrips[p]->vol.setValue(strips[from]->vol.getValue()); vstState[padBase + p] = vstState[from]; }
                    secs[numSec + p].notes.push_back({ padBase + p, jlimit(0, 127, el->getIntAttribute("k")), el->getDoubleAttribute("s"), el->getDoubleAttribute("l"), false, jlimit(1, 127, el->getIntAttribute("v", 100)) });
                } else if (el->hasTagName("SECTION") && i < numSec) {
                    auto& d = secs[i++]; d.bars = jmax(0.5, el->getDoubleAttribute("bars", 1)); d.midiPlus = el->getIntAttribute("plus"); d.dest = el->getIntAttribute("dest"); d.onBar = el->getBoolAttribute("onbar"); d.fade.clear(); for (auto& line : StringArray::fromTokens(el->getStringAttribute("fade"), ";", "")) { const auto v = StringArray::fromTokens(line, " ", ""); if (v.size() == 5) d.fade[v[0].getIntValue()] = { v[1].getDoubleValue(), v[2].getDoubleValue(), v[3].getDoubleValue(), v[4].getDoubleValue() }; } d.notes.clear();
                    d.events.clear();
                    for (auto* n : el->getChildIterator()) if (n->hasTagName("E")) d.events.push_back({ jlimit(0, tracks - 1, n->getIntAttribute("t")), n->getIntAttribute("y"), n->getDoubleAttribute("s"), n->getIntAttribute("v") });
                    else d.notes.push_back({ jlimit(0, tracks - 1, n->getIntAttribute("t")), jlimit(0, 127, n->getIntAttribute("k")), n->getDoubleAttribute("s"), n->getDoubleAttribute("l"), false, jlimit(1, 127, n->getIntAttribute("v", 100)) });
                }
            }
            layoutMixer(); fit(); resetHistory(); for (int p = 0; p < numPads; ++p) for (auto& n : secs[numSec + p].notes) setup(n.track);
            current = file; saveDir = current.getParentDirectory(); lastXml = makeXml()->toString();
    }
};

struct Canvas : Component, private Timer {
    Engine& e; AudioDeviceManager& dm;
    Canvas(Engine& en, AudioDeviceManager& d) : e(en), dm(d) {
        setSize(1900, 912);
        setWantsKeyboardFocus(true);
        skinNo = 1;   // hanya skin hitam
        loadMap(false); loadMap(true);
        const auto xy = StringArray::fromTokens(file("PCAArtPos.txt").loadFileAsString(), false);
        if (xy.size() == 2) artPos = { jlimit(490, 1326, xy[0].getIntValue()), jlimit(44, 186, xy[1].getIntValue()) };
        page = false;
        btn("FILE", { 8, 2, 90, 34 }, [this] { fileMenu(); });
        btn("MIDI LEARN", { 1674, 2, 104, 34 }, [this] { openLearn(true); });
        btn("STYLE CREATOR", { 1786, 2, 106, 34 }, [this] { show(true); });
        initFolders();
        btn("STYLE", { 16, 50, 450, 30 }, [this] { currentDir().revealToUser(); });
        for (int i = 0; i < numFolders; ++i)
            folderB[i] = btn(folderName(i), { 16, 83 + i * 46, 90, 43 }, [this, i] { cat = i; sub = 0; refreshStyles(); });
        for (int i = 0; i < maxSubs; ++i)
            subB[i] = btn({}, { 110, 83 + i * 46, 100, 43 }, [this, i] { sub = i; refreshStyles(); });
        for (int i = 0; i < 16; ++i) {
            auto* b = add(new StyleButton(String()), { 214 + (i % 2) * 127, 83 + (i / 2) * 35, 125, 33 });
            styleB[i] = b;
            b->onClick = [this, i] { pickStyle(i); };
            b->edit = [this, i] {
                const File f = styleFiles[i]; if (!f.existsAsFile()) return;
                pickStyle(i); show(true); };
        }
        for (int i = 0; i < 3; ++i) faders[i] = fader({ 1566 + i * 111, 196, 104, 130 }, i == 0 ? 3 : i == 1 ? 0 : 4, 0);
        for (int i = 0; i < 3; ++i) faders[i]->onValueChange = [this, i] {
            const int ch[] = { 3, 0, 4 }; const float db = (float) faders[i]->getValue();
            shownLevel[i] = db; e.vfxAmt[i][2] = db; e.setVolume(ch[i], db); };
        const char* parts3[] = { "LEFT", "RH 1", "RH 2" };
        for (int i = 0; i < 3; ++i) partB[i] = btn(parts3[i], { 1564 + i * 111, 332, 108, 30 }, [this, i] { if (!ModifierKeys::currentModifiers.isPopupMenu()) e.power(i, !e.on[i]); });
        for (int i = 0; i < 3; ++i) { partB[i]->getProperties().set("lamp", true); partB[i]->addMouseListener(this, false); partB[i]->setTriggeredOnMouseDown(true); }
        pageA.add(&keyboard); addAndMakeVisible(keyboard); keyboard.setBounds(126, 394, 886, 48);
        pageA.add(&splitHandle); addAndMakeVisible(splitHandle); splitHandle.setBounds(126, 376, 886, 18);
        keyboard.setOctaveForMiddleC(4); keyboard.setAvailableRange(36, 96); keyboard.setScrollButtonsVisible(false); keyboard.setKeyWidth(886.0f / 36.0f);
        keyboard.setWantsKeyboardFocus(false); keyboard.setMouseClickGrabsKeyboardFocus(false);
        acmp = btn("ACMP", { 16, 462, 52, 56 }, [this] { e.acmp = !e.acmp; });
        syncA = btn("SYNC START", { 72, 462, 100, 56 }, [this] { e.syncStart = !e.syncStart; });
        syncB = btn("SYNC STOP", { 176, 462, 100, 56 }, [this] { e.syncStop = !e.syncStop; });
        play = btn("PLAY", { 280, 462, 54, 56 }, [this] { e.start(); });
        stopB = btn("STOP", { 338, 462, 54, 56 }, [this] { e.stop(); });
        auto step = [this](int x, std::function<void(int)> f) {
            btn("-", { x, 462, 32, 56 }, [f] { f(-1); }); btn("+", { x + 36, 462, 32, 56 }, [f] { f(1); }); };
        step(466, [this](int v) { e.trans = jlimit(-12, 12, e.trans + v); saveSession(); });   // transpose berlaku di semua bank
        step(590, [this](int v) { e.oct = jlimit(-2, 2, e.oct + v); });
        step(760, [this](int v) { e.tempo = jlimit(40, 240, e.tempo + v); });
        resetT = btn("RESET TEMPO", { 836, 462, 110, 56 }, [this] { e.tempo = 110; });
        panicB = btn("PANIC", { 952, 462, 62, 56 }, [this] { e.panic(); });
        btn("FADE IN", { 16, 524, 104, 40 }, [this] { e.fadeIn(); });
        btn("FADE OUT", { 124, 524, 104, 40 }, [this] { e.fadeOut(); });
        const int padKeys[] = { 49, 39, 54, 56 };   // crash, clap, tamborin, cowbell
        for (int i = 0; i < 4; ++i) {
            auto* b = add(new StyleButton("PAD " + String(i + 1)), { 280 + i * 94, 524, 90, 40 });
            padBtn[i] = b;
            b->item = "Edit";
            b->extra = [this, i](PopupMenu& m) { padMenu(m, i); };
            b->onClick = [this, i, k = padKeys[i]] { if (e.toggleLoop(i)) return; if (!maker || !maker->playPad(i)) e.pad(k); };   // pad kosong: bunyi bawaan
            b->edit = [this, i] {
                ensureMaker();   // pad yang diedit selalu milik style yang sedang dipilih
                if (styleSel.hasFileExtension("vstyle") && styleSel.existsAsFile() && maker->current != styleSel) { maker->refreshInstruments(); maker->loadStyle(styleSel); }
                show(true); maker->select(StyleCreator::numSec + i); };
        }
        e.fingering = jlimit(0, 2, file("PCAFingering.txt").loadFileAsString().getIntValue());
        multiB = btn("MULTI FINGER", { 656, 524, 176, 40 }, [this] { setFingering(1); });
        onBassB = btn("FINGERED ON BASS", { 836, 524, 178, 40 }, [this] { setFingering(2); });
        setFingering(-1);
        btn("PC LEARN", { 1562, 2, 104, 34 }, [this] { openLearn(false); });
        eqBtn = btn("EQ", { 496, 50, 68, 28 }, [this] { togglePop(eqPanel); });
        eqPanel.title = "EQ STYLE"; eqPanel.marks = { "60", "150", "400", "1K", "3.5K", "10K" };
        addChildComponent(eqPanel); eqPanel.setBounds(496, 82, 412, 204);
        masterBtn = btn("MASTER", { 568, 50, 90, 28 }, [this] { togglePop(masterPanel); });
        masterPanel.title = "MASTER SOUND"; masterPanel.marks = { "TEBAL", "JERNIH", "LEBAR", "PADAT" };
        addChildComponent(masterPanel); masterPanel.setBounds(568, 82, 280, 204);
        StringArray saved; saved.addLines(file("PCAMaster.txt").loadFileAsString());
        const bool stored = saved.size() >= 5;
        const int preset[] = { 40, 40, 30, 30 };
        for (int i = 0; i < 4; ++i) {
            masterF[i] = popMaster.add(new Slider(Slider::LinearVertical, Slider::TextBoxBelow));
            masterF[i]->setWantsKeyboardFocus(false); masterF[i]->setMouseClickGrabsKeyboardFocus(false);
            masterF[i]->setRange(0, 100, 1); masterF[i]->setValue(stored ? saved[i + 1].getIntValue() : preset[i], dontSendNotification);
            masterPanel.addAndMakeVisible(masterF[i]); masterF[i]->setBounds(8 + i * 66, 42, 66, 124);
            masterF[i]->onValueChange = [this] { applyMaster(); };
        }
        masterOn.setClickingTogglesState(true); masterOn.setWantsKeyboardFocus(false);
        masterOn.setToggleState(!stored || saved[0] == "1", dontSendNotification);
        masterPanel.addAndMakeVisible(masterOn); masterOn.setBounds(8, 170, 264, 28);
        masterOn.onClick = [this] { applyMaster(); };
        applyMaster();
        StringArray eqSaved; eqSaved.addLines(file("PCAEq6.txt").loadFileAsString());
        for (int i = 0; i < 6; ++i) {
            const float db = eqSaved[i].getFloatValue();
            eqF[i] = popEq.add(new Slider(Slider::LinearVertical, Slider::NoTextBox));
            eqF[i]->setWantsKeyboardFocus(false); eqF[i]->setMouseClickGrabsKeyboardFocus(false);
            eqF[i]->setRange(-26, 12, 1); eqF[i]->setValue(db, dontSendNotification);
            eqPanel.addAndMakeVisible(eqF[i]); eqF[i]->setBounds(8 + i * 66, 46, 66, 148);
            e.setEq(i, db);
            eqF[i]->onValueChange = [this, i] { e.setEq(i, (float) eqF[i]->getValue());
                StringArray v; for (auto* f : eqF) v.add(String(f->getValue()));
                file("PCAEq6.txt").replaceWithText(v.joinIntoString("\n")); };
        }
        saveB = btn("SAVE", { 1529, 534, 80, 28 }, [this] { saving = !saving; });
        bankSet = jlimit(0, numBankSets - 1, file("PCABankSet.txt").loadFileAsString().getIntValue());
        bankTitle = add(new Label(), { 1050, 374, 145, 28 });
        bankTitle->setEditable(true); bankTitle->setJustificationType(Justification::centred);
        bankTitle->setColour(Label::backgroundColourId, Colour(0xff1e88ff)); bankTitle->setColour(Label::textColourId, Colours::black);
        bankTitle->setColour(Label::textWhenEditingColourId, Colours::black);
        bankTitle->onTextChange = [this] { titleFile().replaceWithText(bankTitle->getText().trim()); showTitle(); };
        showTitle();
        add(new IconButton(0), { 1199, 374, 34, 28 })->onClick = [this] { changeBankSet(-1); };
        add(new IconButton(1), { 1606, 374, 34, 28 })->onClick = [this] { changeBankSet(1); };
        add(new IconButton(2), { 1648, 374, 34, 28 })->onClick = [this] { saveBank(); };
        for (int i = 0; i < 16; ++i) { bankB[i] = btn(String(i + 1), bankRect(i), [this, i] { if (ModifierKeys::currentModifiers.isPopupMenu()) return; select(i); bank(i); });
            bankB[i]->setTriggeredOnMouseDown(true); bankB[i]->addMouseListener(this, false); bankLabel(i); }
        widgets.add(nameBox = new Label()); addChildComponent(nameBox);
        nameBox->onEditorHide = [this] { nameBox->setVisible(false); };
        nameBox->setEditable(true); nameBox->setJustificationType(Justification::centred);
        nameBox->setColour(Label::backgroundColourId, Colours::white); nameBox->setColour(Label::textColourId, Colours::black);
        nameBox->setColour(Label::textWhenEditingColourId, Colours::black);
        nameBox->onTextChange = [this] { nameFile(current).replaceWithText(nameBox->getText()); bankLabel(current); };
        select(0);
        btn("MIDI / AUDIO", { 102, 2, 170, 34 }, [this] {
            DialogWindow::LaunchOptions o;
            auto* p = new AudioDeviceSelectorComponent(dm, 0, 0, 2, 8, true, false, true, false);
            p->setSize(520, 440);
            o.content.setOwned(p); o.dialogTitle = "Audio / MIDI"; o.launchAsync(); });
        btn("VST", { 1050, 534, 360, 28 }, [this] { toggleList(); });
        btn("EDIT VST", { 1414, 534, 111, 28 }, [this] {
            PopupMenu m; const char* n[] = { "LEFT", "RH 1", "RH 2" };
            for (int p = 0; p < 3; ++p) if (e.vst[p]) m.addItem(String(n[p]) + ": " + e.vst[p]->getName(), [this, p] { editVst(p); });
            if (m.getNumItems() == 0) message = "Pilih VST dulu"; else m.showMenuAsync({}); });
        mixScroll = slider({ 20, 576, 1868, 12 }, false);
        mixScroll->getProperties().set("scroll", true);
        mixScroll->setRange(0, numTracks - 8, 1);
        mixScroll->onValueChange = [this] { mixOff = (int) mixScroll->getValue(); layoutMixer(); repaint(); };
        for (int i = 0; i < numTracks; ++i) {
            const int ch = i == 1 ? 1 : i == 2 ? 2 : i == 7 ? 9 : -1;
            auto* sb = btn("S", { 0, 610, 24, 24 }, [] {});
            auto* m = btn("M", { 0, 610, 24, 24 }, [] {});
            auto* f = fader({ 0, 640, 120, 156 }, ch, 0);
            sb->onClick = [this, sb, i] {
                if (!isLive() || i >= maker->tracks) { soon(); return; }
                sb->setToggleState(!sb->getToggleState(), dontSendNotification);
                maker->strips[i]->solo.setToggleState(sb->getToggleState(), dontSendNotification); };
            f->onValueChange = [this, f, ch, i] {
                if (isLive()) { if (i < maker->tracks) maker->strips[i]->vol.setValue(f->getValue()); }
                else if (ch >= 0) e.setVolume(ch, (float) f->getValue());
                else soon(); };
            m->onClick = [this, m, f, ch, i] {
                if (isLive()) {
                    if (i >= maker->tracks) return;
                    m->setToggleState(!m->getToggleState(), dontSendNotification);
                    maker->strips[i]->mute.setToggleState(m->getToggleState(), dontSendNotification); return; }
                if (ch < 0) { soon(); return; }
                m->setToggleState(!m->getToggleState(), dontSendNotification);
                e.setVolume(ch, m->getToggleState() ? -26.0f : (float) f->getValue()); };
            soloB[i] = sb; muteB[i] = m; mixF[i] = f;
        }
        layoutMixer();
        const char* parts[] = { "INTRO 1", "INTRO 2", "INTRO 3", "INTRO 4", "INTRO 5", "INTRO 6", "INTRO 7", "INTRO 8",
            "VAR 1", "VAR 2", "VAR 3", "VAR 4", "VAR 5", "VAR 6", "VAR 7", "VAR 8",
            "FILL 1", "FILL 2", "FILL 3", "FILL 4", "BREAK", "END 1", "END 2", "END 3", "END 4" };
        for (int i = 0; i < 25; ++i) {
            const int s = i == 0 ? Intro : i == 8 ? MainA : i == 9 ? MainB : i == 16 ? Fill : i == 21 ? Ending : -1;
            // biru muda (intro), hijau muda (variation), kuning (fill), orange (break), merah hati (ending)
            const uint32 off = i < 8 ? 0xff7fd4ff : i < 16 ? 0xff7ee87e : i < 20 ? 0xffffd800 : i == 20 ? 0xffff8c00 : 0xffc4143c;
            const uint32 on  = i < 8 ? 0xffb8ecff : i < 16 ? 0xffb4ffb4 : i < 20 ? 0xffffff4d : i == 20 ? 0xffffab33 : 0xffff2d55;
            auto* b = partsB[i] = add(new LampButton(parts[i], Colour(off), Colour(on)), { 10 + i * 1888 / 25, 824, 73, 66 });
            b->onClick = [this, s, i] { if (isLive()) maker->liveSelect(i); else if (s < 0) soon(); else if (e.playing) e.pending = s; else e.section = s; };
            if (s >= 0) secBtn[s] = b;
        }
        auto* editPic = btn("EDIT", { 1566, 177, 42, 18 }, [this] {   // ganti / hapus gambar preview
            const String keepName = shownName;
            if (shownName.isEmpty() && bankPic.isNotEmpty()) pictureMenu("Gambar " + bankPic.replace("_", " "), bankPic);
            else pictureMenu(shownName.isNotEmpty() ? shownName : partName[1]);
            shownName = keepName; });
        editPic->getProperties().set("small", true);
        page = true;
        btn("< MAIN", { 8, 2, 170, 34 }, [this] { show(false); });
        btn("Buka Style", { 16, 50, 180, 40 }, [this] { choose(currentDir(), "*.pcstyle", false, [this](File f) {
            const auto t = f.loadFileAsString(); int i = 0;
            if (t.length() >= 96) for (auto& v : e.drum) for (auto& r : v) for (auto& b : r) b = t[i++] == '1';
            shown = -1; }); });
        btn("Simpan Style", { 204, 50, 180, 40 }, [this] {
            if (styleName.isNotEmpty()) savePattern(styleFile(styleName));
            else choose(currentDir(), "*.pcstyle", true, [this](File f) { savePattern(f.withFileExtension("pcstyle")); refreshStyles(); }); });
        btn("Reset Pola", { 392, 50, 180, 40 }, [this] { e.resetPattern(); shown = -1; });
        btn("START / STOP", { 600, 50, 180, 40 }, [this] { if (e.playing) e.stop(); else e.start(); });
        btn("Main A", { 788, 50, 120, 40 }, [this] { if (e.playing) e.pending = MainA; else e.section = MainA; });
        btn("Main B", { 916, 50, 120, 40 }, [this] { if (e.playing) e.pending = MainB; else e.section = MainB; });
        for (int r = 0; r < 3; ++r)
            for (int n = 0; n < 16; ++n) {
                grid[r][n] = add(new ToggleButton(), { 160 + n * 108, 180 + r * 170, 40, 40 });
                grid[r][n]->setColour(ToggleButton::tickColourId, Colours::black);
                grid[r][n]->setColour(ToggleButton::tickDisabledColourId, Colours::black);
                grid[r][n]->onClick = [this, r, n] { e.drum[jmax(0, shown)][r][n] = grid[r][n]->getToggleState(); };
            }
        ghost.setInterceptsMouseClicks(false, false); ghost.setColour(Label::backgroundColourId, Colours::black.withAlpha(0.8f)); ghost.setColour(Label::textColourId, Colours::white);
        addChildComponent(ghost);
        message = "Memuat suara, mohon tunggu...";
        applySkin();
        show(false);
        startTimerHz(30);
        hitPoll.f = [this] { pollHits(); }; hitPoll.startTimer(4);
    }

    void loadSounds() {
        const Stopwatch sw("SoundFont + sesi");
        message = "Siap";
        StringArray fonts; fonts.addLines(file("PCArrangerSF2.txt").loadFileAsString());
        std::vector<File> files; std::vector<std::future<tsf*>> jobs;   // semua SoundFont dibaca bersamaan
        for (auto& path : fonts) if (File::isAbsolutePath(path) && File(path).existsAsFile()) {
            files.push_back(File(path)); jobs.push_back(std::async(std::launch::async, Engine::readFont, File(path))); }
        for (size_t i = 0; i < files.size(); ++i) loadFont(files[i], jobs[i].get());   // urutan preset tetap sama
        ensureMaker(); maker->report = [this](const String& m) { message = m; };
        restoreSession();   // yang terakhir dipakai dulu
        warmBanks();        // sisanya menyusul
        Component::SafePointer<StyleCreator> drum(maker.get());
        Timer::callAfterDelay(800, [drum] { if (drum) drum->preloadDrum(); });
    }

    Rectangle<int> artBox() const { return { 893, 88, 240, 160 }; }   // tetap di tengah layar
    void mouseDrag(const MouseEvent& ev) override {
        if (!draggingArt || ev.eventComponent != this) return;
        const auto p = ev.getPosition() - artGrab;
        artPos = { jlimit(490, 490 + 1046 - 210, p.x), jlimit(44, 44 + 282 - 140, p.y) };
        repaint();
    }
    void mouseUp(const MouseEvent& ev) override {
        if (!draggingArt || ev.eventComponent != this) return;
        draggingArt = false;
        file("PCAArtPos.txt").replaceWithText(String(artPos.x) + " " + String(artPos.y));
    }
    void mouseDown(const MouseEvent& ev) override {
        for (int i = 0; i < 3; ++i) if (ev.eventComponent == partB[i] && ev.mods.isPopupMenu()) pickInstrument(i);
        for (int i = 0; i < 16; ++i) if (ev.eventComponent == bankB[i] && ev.mods.isPopupMenu()) {   // klik kanan angka bank = edit nama
            select(i); nameBox->setBounds(bankB[i]->getBounds()); nameBox->setVisible(true); nameBox->toFront(false); nameBox->showEditor(); }
    }
    void paint(Graphics& g) override {
        g.fillAll(Colour(skin().bg));
        if (!creator) drawStrip(g);
        g.setColour(Colour(skin().ink)); g.setFont(FontOptions(24.0f, Font::bold));
        if (creator) g.drawText(maker && maker->cur >= StyleCreator::numSec ? "EDIT PAD" : "STYLE CREATOR", 650, 0, 600, 40, Justification::centred);
        else drawTitle(g);
        g.setFont(FontOptions(17.0f));
        if (creator) {
            const char* rows[] = { "KICK", "SNARE", "HI-HAT" };
            for (int r = 0; r < 3; ++r) g.drawText(rows[r], 30, 180 + r * 170, 110, 40, Justification::left);
            for (int n = 0; n < 16; ++n) g.drawText(String(n + 1), 160 + n * 108, 130, 40, 30, Justification::centred);
            return;
        }
        const Rectangle<int> panels[] = { { 10, 44, 462, 320 }, { 1556, 44, 342, 320 }, { 10, 372, 1012, 196 },
                                          { 1040, 372, 868, 196 }, { 10, 574, 1888, 224 } };
        g.setColour(Colour(skin().panel));
        for (auto& r : panels) g.fillRoundedRectangle(r.toFloat(), 6);
        g.setColour(skinNo == 0 ? Colours::black : Colours::white.withAlpha(0.2f));
        for (auto& r : panels) g.drawRoundedRectangle(r.toFloat(), 6.0f, 1.0f);
        tintNow = tintNow.interpolatedWith(tint, 0.12f);   // pindah warna secara halus
        const Colour deep = tintNow.darker(0.4f);
        ColourGradient sky(tintNow.brighter(0.12f), 490.0f, 44.0f, deep, 490.0f, 326.0f, false);
        sky.addColour(0.5, tintNow);
        g.setGradientFill(sky);
        g.fillRect(490, 44, 1046, 282);
        g.setColour(Colours::white.withAlpha(0.22f));   // gelombang suara samar di belakang gambar preview
        for (int k = 0; k < 61; ++k) {
            const float h = 10.0f + (float) ((k * 37) % 11) * 2.5f + bars[(k * 7) % numBars] * 160.0f;
            g.fillRoundedRectangle(711.5f + k * 10.0f, 168.0f - h * 0.5f, 3.0f, h, 1.5f);
        }
        const File art = maker && (isLive() || styleName.isEmpty()) ? maker->pictureFile : File();
        if (art.getFullPathName() != artPath) { artPath = art.getFullPathName(); artImage = art.existsAsFile() ? ImageFileFormat::loadFrom(art) : Image(); }
        {
            const Rectangle<int> box = artBox();
            g.setColour(Colours::black.withAlpha(0.75f)); g.fillRoundedRectangle(box.toFloat(), 6.0f);
            if (artImage.isValid()) g.drawImageWithin(artImage, box.getX() + 4, box.getY() + 4, box.getWidth() - 8, box.getHeight() - 8, RectanglePlacement::centred);
            g.setColour(Colours::white.withAlpha(0.7f)); g.drawRoundedRectangle(box.toFloat(), 6.0f, 1.5f);
        }
        preview(g);
        const String styleTitle = styleName.isNotEmpty() ? styleName : styleSel.existsAsFile() ? styleSel.getFileNameWithoutExtension() : String("Belum ada style");
        const String heading = styleTitle + "   |   " + String(e.tempo.load()) + " BPM";
        g.setFont(FontOptions(22.0f, Font::bold));
        g.setColour(Colours::black.withAlpha(0.7f)); g.drawText(heading, 702, 254, 626, 26, Justification::centred);   // bayangan agar terbaca di atas grafik
        g.setColour(Colours::white); g.drawText(heading, 700, 252, 626, 26, Justification::centred);
        g.setFont(FontOptions(17.0f));
        g.setColour(deep); g.fillRect(490, 326, 1046, 38);
        g.setColour(Colours::white);
        g.drawText(info, 500, 334, 736, 24, Justification::left);
        drawPosition(g);
        g.setFont(FontOptions(17.0f));
        g.setColour(Colours::white); g.fillRoundedRectangle(16.0f, 394.0f, 100.0f, 48.0f, 5.0f);
        g.setColour(Colour(0xff1e88ff)); g.drawRoundedRectangle(16.0f, 394.0f, 100.0f, 48.0f, 5.0f, 1.0f);
        g.setColour(Colour(0xff111111)); g.setFont(FontOptions(13.0f, Font::bold));
        g.drawText("SPLIT POINT", 16, 398, 100, 16, Justification::centred);
        g.setFont(FontOptions(19.0f, Font::bold));
        g.drawText(MidiMessage::getMidiNoteName(e.split, true, true, 4), 16, 417, 100, 20, Justification::centred);
        g.setFont(FontOptions(17.0f)); g.setColour(Colour(skin().ink));
        g.drawText("TRANS " + String(e.trans.load()), 396, 478, 70, 24, Justification::centred);
        g.drawText("OCT " + String(e.oct.load()), 524, 478, 62, 24, Justification::centred);
        g.drawText("TEMPO " + String(e.tempo.load()), 660, 478, 98, 24, Justification::centred);
        const char* mx[] = { "Rhythm", "Bass", "Chord 1", "Chord 2", "Pad", "Phrase 1", "Phrase 2", "Drums" };
        for (int i = 0; i < 8; ++i) {
            const int t = mixOff + i;
            g.drawText(t < styleTracks.size() ? styleTracks[t] : t < 8 ? String(mx[t]) : "Track " + String(t + 1), 68 + i * 236, 589, 120, 20, Justification::centred);
        }
        g.drawText("BANK MEMORIES", 1240, 374, 360, 28, Justification::centred);
    }

    bool keyPressed(const KeyPress& k) override {
        if (learnBox && learnMidi == false && waiting >= 0) {
            if (k.getKeyCode() != KeyPress::escapeKey) assign(false, waiting, k.getKeyCode());
            waiting = -1; refreshLearn(); return true;
        }
        if (k.getKeyCode() == KeyPress::escapeKey && learnBox) { closeLearn(); return true; }
        if (learnBox) return false;
        if (creator) return maker != nullptr && maker->keyPressed(k);
        for (int a = 0; a < numActions; ++a) if (pcMap[a] != 0 && pcMap[a] == k.getKeyCode()) { perform(a); return true; }
        return false;
    }

    void saveAll() {
        warmer.stopTimer(); saveSession(); persistSwam();
        if (maker) { maker->warm.stopTimer(); maker->autosave.stopTimer(); maker->padStop(); maker->grabAll(); maker->autoSave(); }
    }
private:
    SplitKeys keyboard { e }; SplitHandle splitHandle { keyboard };
    Point<int> artPos { 1316, 84 }, artGrab; bool draggingArt = false;
    TextButton* bankB[16] {}; Label* nameBox = nullptr; Label ghost; int current = 0;
    static constexpr int numBankSets = 32, numBars = 40, numActions = 50;
    TextButton *resetT, *stopB, *panicB, *partsB[25] {};
    Slider* eqF[6] {};
    std::unique_ptr<StyleCreator> maker;
    static constexpr int numTracks = 16;
    Slider* mixScroll = nullptr; Slider* mixF[numTracks] {}; TextButton* soloB[numTracks] {}; TextButton* muteB[numTracks] {}; int mixOff = 0;
    static constexpr int numFolders = 6, maxSubs = 8;
    TextButton *folderB[numFolders] {}, *subB[maxSubs] {}, *styleB[16] {}, *eqBtn = nullptr;
    PopPanel eqPanel; OwnedArray<Slider> popEq;
    PopPanel masterPanel; OwnedArray<Slider> popMaster; Slider* masterF[4] {}; TextButton masterOn, *masterBtn = nullptr;
    int cat = 0, sub = 0; File styleDir, styleSel, styleFiles[16];
    int pcMap[numActions] {}, midiMap[numActions] {}, waiting = -1; bool learnMidi = false;
    std::unique_ptr<LearnBox> learnBox; OwnedArray<TextButton> learnButtons;
    Label* bankTitle = nullptr; int bankSet = 0, listPart = -1;
    Slider* faders[3] {}; TextButton* partB[3] {}; 
    int inst[3] { -1, -1, -1 };
    String styleName, vstPath[3], partName[3];
    StringArray styleTracks;   // nama track sesuai Style Creator
    VST3PluginFormat vst3;
    std::map<String, std::unique_ptr<AudioPluginInstance>> pool;
    std::set<AudioPluginInstance*> touched;   // editornya pernah dibuka, suaranya mungkin sudah diubah
    struct PartVst { int p; String path, state; };
    std::vector<PartVst> warmList; size_t warmPos = 0; StyleCreator::Ticker warmer;
    int lastBank = -1; bool restoring = false;
    std::unique_ptr<PluginWindow> editor[3];
    Colour tint { 0xff283384 }, tintNow { 0xff283384 };   // warna latar layar utama
    Image picture, artImage; String pictureFor { "?" }, shownName, artPath, bankPic;
    std::unique_ptr<Viewport> list;
    float shownLevel[3] {}; bool locked[3] {}, wasLearning[3] {}; float hue = 0.0f, bars[numBars] {};
    OwnedArray<Component> widgets; Array<Component*> pageA, pageB;
    TextButton *padBtn[4] {}, *multiB = nullptr, *onBassB = nullptr;
    TextButton *acmp, *syncA, *syncB, *play, *saveB, *secBtn[5] {};
    ToggleButton* grid[3][16];
        std::unique_ptr<FileChooser> chooser;
    String message, info;
    bool page = false, creator = false, saving = false;
    int shown = -1;

    void applySkin() {
        for (auto& row : grid) for (auto* t : row) if (t) for (int id : { ToggleButton::tickColourId, ToggleButton::tickDisabledColourId }) t->setColour(id, Colour(skin().ink));
        for (auto* w : widgets) if (auto* sl = dynamic_cast<Slider*>(w)) sl->setColour(Slider::backgroundColourId, Colour(skin().track));
        repaint();
    }
    // Aksi 0-15 = bank, 16-17 = tempo (PC learn); 18-46 = kontrol style (MIDI learn)
    static String actionName(int a) {
        if (a < 16) return "Bank " + String(a + 1);
        const char* n[] = { "Tempo -", "Tempo +", "Intro 1", "Intro 2", "Intro 3", "Intro 4", "Intro 5", "Intro 6",
            "Variation 1", "Variation 2", "Variation 3", "Variation 4", "Variation 5", "Variation 6", "Variation 7", "Variation 8",
            "Fill In 1", "Fill In 2", "Fill In 3", "Fill In 4", "Break", "Ending 1", "Ending 2", "Ending 3",
            "Sync Start", "Sync Stop", "Start", "Reset Tempo", "ACMP", "Stop", "MIDI Panic", "Intro 7", "Intro 8", "Mute Track 1" };
        return n[a - 16];
    }
    void perform(int a) {
        if (a < 16) { select(a); bank(a); return; }
        if (a < 18) { e.tempo = jlimit(40, 240, e.tempo + (a == 16 ? -1 : 1)); return; }
        if (a == 49) {   // tekan: mute, tekan lagi: nyala
            if (muteB[0]->onClick) muteB[0]->onClick();
            if (maker && isLive() && muteB[0]->getToggleState()) e.cOff(0);   // not yang sedang bunyi ikut diam
            return;
        }
        TextButton* target = nullptr;
        if (a == 47 || a == 48) target = partsB[a - 41];      // Intro 7-8
        else if (a < 24) target = partsB[a - 18];                  // Intro 1-6
        else if (a < 37) target = partsB[8 + a - 24];         // Var 1-8, Fill 1-4, Break
        else if (a < 40) target = partsB[21 + a - 37];        // Ending 1-3
        else { TextButton* t[] = { syncA, syncB, play, resetT, acmp, stopB, panicB }; target = t[a - 40]; }
        if (target && target->onClick) target->onClick();
    }
    StyleCreator::Ticker hitPoll;
    void pollHits() {
        for (int code : e.takeHits()) {
            if (learnBox && learnMidi && waiting >= 0) { assign(true, waiting, code); waiting = -1; refreshLearn(); }
            else for (int a = 18; a < numActions; ++a) if (midiMap[a] == code) { perform(a); break; }
        }
    }
    static File mapFile(bool midi) { return file(midi ? "PCAMidiMap.txt" : "PCAPcKeys.txt"); }
    void loadMap(bool midi) {
        StringArray v; v.addLines(mapFile(midi).loadFileAsString());
        for (int a = 0; a < numActions; ++a) (midi ? midiMap : pcMap)[a] = v[a].getIntValue();
        if (midi) listen();
    }
    void listen() { e.listen(std::vector<int>(midiMap, midiMap + numActions), learnBox && learnMidi && waiting >= 0); }
    void assign(bool midi, int action, int code) {
        auto* map = midi ? midiMap : pcMap;
        for (int a = 0; a < numActions; ++a) if (code != 0 && map[a] == code) map[a] = 0;   // satu tombol, satu fungsi
        map[action] = code;
        StringArray v; for (int a = 0; a < numActions; ++a) v.add(String(map[a]));
        mapFile(midi).replaceWithText(v.joinIntoString("\n"));
    }
    static String codeName(bool midi, int code) {
        if (code == 0) return "-";
        if (!midi) return KeyPress(code).getTextDescription().toUpperCase();
        const int type = (code >> 8) & 0xf0, ch = ((code >> 8) & 0x0f) + 1;
        return String(type == 0x90 ? "Note " : type == 0xb0 ? "CC " : "PC ") + String(code & 0xff) + " (ch " + String(ch) + ")";
    }
    // urutan tampilan: Intro 7 dan 8 diletakkan setelah Intro 6
    static int learnAction(bool midi, int i) { return !midi ? i : i < 6 ? 18 + i : i < 8 ? 41 + i : i < 31 ? 16 + i : 49; }
    void refreshLearn() {
        for (int i = 0; i < learnButtons.size() - 2; ++i) {
            const int a = learnAction(learnMidi, i);
            learnButtons[i]->setButtonText(actionName(a) + "\n" + (a == waiting ? String(learnMidi ? "tekan di controller..." : "tekan tombol...") : codeName(learnMidi, (learnMidi ? midiMap : pcMap)[a])));
            learnButtons[i]->setToggleState(a == waiting, dontSendNotification);
        }
        listen();
    }
    void closeLearn() { learnButtons.clear(); learnBox.reset(); waiting = -1; listen(); }
    void openLearn(bool midi) {
        const bool same = learnBox && learnMidi == midi;
        closeLearn(); list.reset(); closePops();
        if (same) return;
        learnMidi = midi;
        const int count = midi ? numActions - 18 : 18, rows = (count + 5) / 6;
        learnBox = std::make_unique<LearnBox>();
        learnBox->title = midi ? "MIDI LEARN  (klik kanan = hapus)" : "PC LEARN  (klik kanan = hapus)";
        addAndMakeVisible(*learnBox);
        learnBox->setBounds(470, 44, 960, 56 + rows * 62);
        auto make = [this](const String& text, Rectangle<int> r) {
            auto* b = learnButtons.add(new TextButton(text)); b->setWantsKeyboardFocus(false); b->setMouseClickGrabsKeyboardFocus(false);
            learnBox->addAndMakeVisible(b); b->setBounds(r); return b;
        };
        for (int i = 0; i < count; ++i) make({}, { 12 + (i % 6) * 157, 48 + (i / 6) * 62, 152, 58 })->onClick = [this, a = learnAction(midi, i)] {
            if (ModifierKeys::currentModifiers.isPopupMenu()) { assign(learnMidi, a, 0); waiting = -1; }
            else waiting = waiting == a ? -1 : a;
            grabKeyboardFocus(); refreshLearn(); };
        make("HAPUS SEMUA", { 690, 8, 140, 34 })->onClick = [this, count] { for (int i = 0; i < count; ++i) assign(learnMidi, learnAction(learnMidi, i), 0); waiting = -1; refreshLearn(); };
        make("TUTUP", { 838, 8, 110, 34 })->onClick = [this] {
            Component::SafePointer<Canvas> safe(this);   // ditutup setelah klik selesai diproses
            MessageManager::callAsync([safe] { if (auto* canvas = safe.getComponent()) canvas->closeLearn(); });
        };
        grabKeyboardFocus(); refreshLearn();
    }
    template <class T> T* add(T* c, Rectangle<int> r) {
        widgets.add(c); (page ? pageB : pageA).add(c); c->setWantsKeyboardFocus(false); c->setMouseClickGrabsKeyboardFocus(false); addAndMakeVisible(c); c->setBounds(r); return c;
    }
    TextButton* btn(const String& t, Rectangle<int> r, std::function<void()> f) {
        auto* b = add(new TextButton(t), r); b->onClick = f; return b;
    }
    Slider* slider(Rectangle<int> r, bool vertical) {
        return add(new Slider(vertical ? Slider::LinearVertical : Slider::LinearHorizontal, Slider::NoTextBox), r);
    }
    Slider* fader(Rectangle<int> r, int ch, double db) {
        auto* f = slider(r, true);
        f->setRange(-26, 12, 1); f->setValue(db, dontSendNotification);
        if (ch >= 0) { e.setVolume(ch, (float) db); f->onValueChange = [this, f, ch] { e.setVolume(ch, (float) f->getValue()); }; }
        else f->onValueChange = [this] { soon(); };
        return f;
    }
    void show(bool c) {
        creator = c; list.reset(); closeLearn();
        if (c) ensureMaker();
        if (maker && c) { maker->refreshInstruments(); if (maker->cur >= StyleCreator::numSec) maker->select(maker->lastSec); }
        if (maker && !c) styleTracks = maker->trackNames();
        if (maker) { maker->setVisible(c); if (c) { e.stop(); maker->toFront(false); } else { maker->liveEnable(maker->hasNotes()); syncMixer(); } }
        for (auto* w : pageA) w->setVisible(!c);
        for (auto* w : pageB) w->setVisible(c);
        closePops();
        if (!c) { layoutMixer(); refreshStyles(); }
        repaint();
    }
    bool isLive() const { return maker != nullptr && maker->liveOn; }
    void ensureMaker() {
        if (maker) return;
        maker = std::make_unique<StyleCreator>(e); addChildComponent(*maker); maker->setTopLeftPosition(0, 40); maker->onBack = [this] { show(false); };
    }
    void stopLive() { if (isLive()) { maker->liveEnable(false); syncMixer(); } }
    // fader, S, M layar utama mengikuti track style
    void syncMixer() {
        for (int i = 0; i < numTracks; ++i) {
            const bool has = isLive() && i < maker->tracks;
            mixF[i]->setValue(has ? maker->strips[i]->vol.getValue() : 0.0, dontSendNotification);
            soloB[i]->setToggleState(has && maker->strips[i]->solo.getToggleState(), dontSendNotification);
            muteB[i]->setToggleState(has && maker->strips[i]->mute.getToggleState(), dontSendNotification);
            const int ch = i == 1 ? 1 : i == 2 ? 2 : i == 7 ? 9 : -1;
            if (!isLive() && ch >= 0) e.setVolume(ch, 0.0f);
        }
    }
    // hanya 8 track yang tampil; sisanya dilihat dengan menggeser slider
    void layoutMixer() {
        for (int i = 0; i < numTracks; ++i) {
            const bool see = !creator && i >= mixOff && i < mixOff + 8;
            const int c = 128 + (i - mixOff) * 236;
            soloB[i]->setTopLeftPosition(c - 27, 610); muteB[i]->setTopLeftPosition(c + 3, 610); mixF[i]->setTopLeftPosition(c - 60, 640);
            soloB[i]->setVisible(see); muteB[i]->setVisible(see); mixF[i]->setVisible(see);
        }
    }
    void setFingering(int mode) {   // tekan lagi tombol yang menyala = kembali ke fingered biasa
        if (mode >= 0) { e.fingering = e.fingering == mode ? 0 : mode; e.bassNote = -1; file("PCAFingering.txt").replaceWithText(String(e.fingering.load())); }
        multiB->setToggleState(e.fingering == 1, dontSendNotification); onBassB->setToggleState(e.fingering == 2, dontSendNotification);
    }
    void soon() { message = "Fitur ini belum tersedia"; }
    static File file(const String& n) { return File::getSpecialLocation(File::userApplicationDataDirectory).getChildFile(n); }
    void loadFont(const File& f, tsf* ready = nullptr) {
        const bool ok = e.load(f, ready);
        if (ok) { file("PCArrangerSF2.txt").replaceWithText(e.fontPaths().joinIntoString("\n")); for (int p = 0; p < 3; ++p) setInstrument(p, inst[p]);
            if (maker) { maker->refreshInstruments(); if (maker->liveOn) for (int i = 0; i < maker->tracks; ++i) maker->setup(i); maker->setupPads(); } }
        message = ok ? "SoundFont: " + f.getFileName() : String("Gagal memuat SoundFont");
    }
    // Penyimpanan default: Documents/V Arranger/Style dan Documents/V Arranger/Instrument
    static File home() { return File::getSpecialLocation(File::userDocumentsDirectory).getChildFile("V Arranger"); }
    static File instrumentDir() { auto d = home().getChildFile("Instrument"); d.createDirectory(); return d; }
    // Simpanan lama di AppData disalin sekali ke Documents, aslinya tidak dihapus.
    static File keep(const String& n) {
        const auto now = instrumentDir().getChildFile(n), old = file(n);
        if (!now.existsAsFile() && old.existsAsFile()) old.copyFileTo(now);
        return now;
    }
    static String folderName(int i) {
        const char* n[] = { "1. POP", "2. DUT", "3. JOWO", "4. KRC", "5. RELIGI", "6. SPOT" };
        return n[i];
    }
    static File folderDir(int i) { return home().getChildFile("Style").getChildFile(folderName(i)); }
    static StringArray subNames(int i) {
        StringArray n;
        for (auto& d : folderDir(i).findChildFiles(File::findDirectories, false)) n.add(d.getFileName());
        n.sortNatural(); return n;
    }
    static void initFolders() {
        instrumentDir();
        const bool first = !home().getChildFile("Style").isDirectory();
        const char* defaults[] = { "Indonesia|Barat|Ballad", "Original|Koplo|Remix", "Campursari|Langgam|Koplo Jowo",
                                   "Asli|Langgam|Stambul", "Sholawat|Qasidah|Rohani", "Iklan|Jingle|Senam" };
        for (int i = 0; i < numFolders; ++i) {
            if (folderDir(i).isDirectory()) continue;   // folder buatan pengguna tidak diubah
            folderDir(i).createDirectory();
            for (auto& n : StringArray::fromTokens(defaults[i], "|", "")) folderDir(i).getChildFile(n).createDirectory();
        }
        if (first)   // style lama pindah (disalin) ke 1. POP / Indonesia
            for (auto& f : file("PCArrangerStyles").findChildFiles(File::findFiles, false, "*.pcstyle"))
                f.copyFileTo(folderDir(0).getChildFile("Indonesia").getChildFile(f.getFileName()));
    }
    File currentDir() const {
        const auto n = subNames(cat);
        return n.isEmpty() ? folderDir(cat) : folderDir(cat).getChildFile(n[jlimit(0, n.size() - 1, sub)]);
    }
    File styleFile(const String& n) const {
        const auto d = styleDir == File() ? currentDir() : styleDir;
        d.createDirectory(); return d.getChildFile(n + ".pcstyle");
    }
    void refreshStyles() {
        const auto subs = subNames(cat);
        const int n = jmin((int) maxSubs, subs.size()), pitch = n > 6 ? 276 / n : 46;
        sub = jlimit(0, jmax(0, n - 1), sub);
        for (int i = 0; i < numFolders; ++i) folderB[i]->setToggleState(i == cat, dontSendNotification);
        for (int i = 0; i < maxSubs; ++i) {
            subB[i]->setVisible(!creator && i < n);
            if (i >= n) continue;
            subB[i]->setButtonText(subs[i]); subB[i]->setBounds(110, 83 + i * pitch, 100, pitch - 3);
            subB[i]->setToggleState(i == sub, dontSendNotification);
        }
        const auto dir = currentDir();
        // style di folder ini, lalu yang disimpan di folder induk / folder Style utama
        Array<File> found; Array<File> dirs { dir };
        dirs.addIfNotAlreadyThere(folderDir(cat)); dirs.addIfNotAlreadyThere(home().getChildFile("Style"));
        for (auto& d : dirs) { auto a = d.findChildFiles(File::findFiles, false, "*.vstyle;*.pcstyle"); a.sort(); found.addArray(a); }
        for (int i = 0; i < 16; ++i) {
            styleFiles[i] = i < found.size() ? found[i] : File();
            styleB[i]->setButtonText(styleFiles[i].getFileNameWithoutExtension());
            styleB[i]->setEnabled(styleFiles[i] != File());
            styleB[i]->setToggleState(styleFiles[i] != File() && styleFiles[i] == styleSel, dontSendNotification);
        }
    }
    void pickStyle(int i) {
        const File f = styleFiles[i]; if (!f.existsAsFile()) return;
        if (f != styleSel) tint = Colour::fromHSV(Random::getSystemRandom().nextFloat(), 0.6f, 0.5f, 1.0f);   // ganti style = warna latar acak, tidak mencolok
        styleSel = f; styleDir = f.getParentDirectory(); hue = i / 16.0f;
        styleTracks.clear();
        if (f.hasFileExtension("pcstyle")) { stopLive(); useStyle(f.getFileNameWithoutExtension()); }
        else {   // style dari Style Creator
            styleName.clear(); for (auto& v : e.drum) for (auto& r : v) for (auto& b : r) b = false; shown = -1;
            ensureMaker(); maker->liveLoad(f); syncMixer();
            if (const auto x = parseXML(f)) {
                e.tempo = x->getIntAttribute("tempo", 110);
                for (auto* t : x->getChildWithTagNameIterator("TRACK")) styleTracks.add(t->getStringAttribute("name"));
            }
            message = "Style: " + f.getFileNameWithoutExtension() + " (klik kanan untuk membuka)";
        }
        refreshStyles();
    }
    void applyMaster() {
        const bool active = masterOn.getToggleState();
        masterOn.setButtonText(active ? "MASTER: ON" : "MASTER: OFF");
        StringArray v { active ? "1" : "0" };
        float x[4];
        for (int i = 0; i < 4; ++i) { x[i] = (float) masterF[i]->getValue() / 100.0f; v.add(String(roundToInt(masterF[i]->getValue()))); }
        e.setMaster(active, x[0], x[1], x[2], x[3]);
        file("PCAMaster.txt").replaceWithText(v.joinIntoString("\n"));
    }
    void closePops() {
        eqPanel.setVisible(false); masterPanel.setVisible(false);
        if (eqBtn) eqBtn->setToggleState(false, dontSendNotification);
        if (masterBtn) masterBtn->setToggleState(false, dontSendNotification);
    }
    void togglePop(PopPanel& p) {
        const bool open = !p.isVisible();
        closePops(); list.reset(); closeLearn();
        p.setVisible(open); if (open) p.toFront(false);
        (&p == &eqPanel ? eqBtn : masterBtn)->setToggleState(open, dontSendNotification);
    }
    // Latar STYLE ELEMENT / MARKER beserta nomor 1-25
    void drawStrip(Graphics& g) {
        g.setColour(Colour(skinNo == 1 ? 0xff000000 : 0xff0c1a30)); g.fillRoundedRectangle(4.0f, 801.0f, 1892.0f, 109.0f, 6.0f);
    }
    // "V Arranger" dalam kotak putih dengan 2 garis hitam tipis
    void drawTitle(Graphics& g) {
        g.setColour(Colours::white); g.fillRoundedRectangle(820.0f, 2.0f, 260.0f, 38.0f, 5.0f);
        g.setColour(Colours::black); g.fillRect(830, 7, 240, 1); g.fillRect(830, 34, 240, 1);
        g.setFont(FontOptions(23.0f, Font::bold)); g.drawText("V Arranger", 820, 9, 260, 24, Justification::centred);
    }
    void savePattern(const File& f) {
        String t; for (auto& v : e.drum) for (auto& r : v) for (auto& b : r) t << (b ? '1' : '0');
        f.replaceWithText(t); message = "Style tersimpan";
    }
    void loadPattern(const File& f) {
        const auto t = f.loadFileAsString(); int i = 0;
        if (t.length() >= 96) for (auto& v : e.drum) for (auto& r : v) for (auto& b : r) b = t[i++] == '1';
        shown = -1;
    }
    void useStyle(const String& n) { styleName = n; e.resetPattern(); shown = -1; loadPattern(styleFile(n)); message = "Style: " + n; }
    void fileMenu() {
        PopupMenu m;
        m.addItem("New Style", [this] { styleName.clear(); for (auto& v : e.drum) for (auto& r : v) for (auto& b : r) b = false; shown = -1; show(true); });
        m.addItem("Open Style...", [this] { choose(currentDir(), "*.pcstyle", false, [this](File f) { styleName.clear(); loadPattern(f); }); });
        m.addItem("Load SoundFont...", [this] { choose(instrumentDir(), "*.sf2", false, [this](File f) { loadFont(f); }); });
        m.addItem("Hapus Semua SoundFont", [this] {
            list.reset(); e.clearFonts(); file("PCArrangerSF2.txt").deleteFile();
            for (int p = 0; p < 3; ++p) refresh(p);
            if (maker) maker->refreshInstruments();
            message = "SoundFont dikosongkan, silakan Load SoundFont"; });
        m.showMenuAsync({});
    }
    // angka bar.ketukan; intro = count in; hijau saat bar terakhir
    void drawPosition(Graphics& g) {
        int bar = 1, beat = 1, total = 1; bool intro; String name;
        if (isLive()) { maker->position(bar, beat, total); intro = maker->liveSec < 8; name = StyleCreator::secName(maker->liveSec); }
        else { beat = (e.playing ? e.pos16.load() / 4 : 0) + 1; intro = e.section == Intro; name = sectionNames[e.section]; }
        const Rectangle<float> box(870.0f, 284.0f, 286.0f, 34.0f);   // tengah, di bawah nama style dan tempo
        g.setColour(Colours::black.withAlpha(0.28f)); g.fillRoundedRectangle(box, 6.0f);
        g.setColour(Colours::white); g.setFont(FontOptions(13.0f, Font::bold));
        g.drawText(intro ? name + " COUNT IN" : name, 878, 285, 150, 16, Justification::left);
        g.drawText("BAR " + String(bar) + " / " + String(total) + (intro ? "  KETUK " + String(beat) : String()), 878, 301, 150, 16, Justification::left);
        g.setColour(e.playing && bar == total ? Colour(0xff00e65a) : Colours::white);
        g.setFont(FontOptions(30.0f, Font::bold));
        g.drawText(intro ? String(bar) : String(bar) + "." + String(beat), 1030, 284, 118, 34, Justification::right);
    }
    void preview(Graphics& g) {
        const String title = shownName.isNotEmpty() ? shownName : partName[1];
        const String n = title.toLowerCase();
        auto has = [&n](const char* words) { for (auto& w : StringArray::fromTokens(words, false)) if (n.contains(w)) return true; return false; };
        const String own = shownName.isEmpty() ? bankPic : String();
        if (title + "|" + own != pictureFor) {
            pictureFor = title + "|" + own;
            picture = own.isNotEmpty() && pictureFile(own).existsAsFile() ? ImageFileFormat::loadFrom(pictureFile(own)) : Image();
            if (picture.isNull()) picture = ImageFileFormat::loadFrom(pictureFile(title));
            if (picture.isNull()) for (auto& f : pictures().findChildFiles(File::findFiles, false, "*.png;*.jpg;*.jpeg;*.gif"))
                if (n.contains(f.getFileNameWithoutExtension().toLowerCase())) { picture = ImageFileFormat::loadFrom(f); break; }
        }
        g.setGradientFill(ColourGradient(Colour::fromHSV(hue, 0.85f, 0.2f, 1.0f), 1562, 50, Colour::fromHSV(hue + 0.12f, 0.6f, 0.6f, 1.0f), 1892, 192, false));
        g.fillRoundedRectangle(1562.0f, 44.0f, 330.0f, 132.0f, 6.0f);
        // nama di bawah gambar, supaya gambar tidak tertutup
        g.setColour(Colours::white); g.setFont(FontOptions(13.0f, Font::bold));
        g.drawText(title, 1612, 177, 230, 18, Justification::centred);
        if (picture.isValid()) {   // gambar ditampilkan utuh (tidak dipotong)
            g.drawImage(picture, Rectangle<float>(1562.0f, 44.0f, 330.0f, 132.0f), RectanglePlacement::stretchToFit);
            return;
        }
        Path p;
        if (has("violin viola cello string guitar bass")) { p.addEllipse(70, 90, 110, 100); p.addEllipse(85, 45, 80, 75); p.addRectangle(117, -20, 16, 90); }
        else if (has("sax trumpet trombone brass horn tuba")) { p.addRoundedRectangle(20, 90, 180, 24, 12); p.addTriangle(170, 102, 250, 50, 250, 154); for (int i = 0; i < 3; ++i) p.addRectangle(70 + i * 30.0f, 60, 14, 32); }
        else if (has("flute clarinet oboe piccolo")) { p.addRoundedRectangle(10, 92, 240, 26, 13); for (int i = 0; i < 6; ++i) p.addEllipse(50 + i * 30.0f, 78, 18, 18); }
        else if (has("drum perc timpani")) { p.addEllipse(50, 40, 160, 60); p.addRectangle(50, 70, 160, 90); p.addEllipse(50, 130, 160, 60); }
        else { p.addRoundedRectangle(0, 60, 260, 110, 10); }
        const bool keys = !has("violin viola cello string guitar bass sax trumpet trombone brass horn tuba flute clarinet oboe piccolo drum perc timpani");
        const auto t = AffineTransform::shear(-0.12f, 0.0f).scaled(0.45f).translated(1672, 50);
        p.setUsingNonZeroWinding(true);
        for (int d = 7; d > 0; --d) { g.setColour(Colour(0xff3a2208)); g.fillPath(p, t.translated((float) d, (float) d)); }
        g.setGradientFill(ColourGradient(Colour(0xfffff0b0), 1672, 62, Colour(0xff9a5a10), 1782, 160, false));
        g.fillPath(p, t);
        if (keys) for (int i = 0; i < 14; ++i) { g.setColour(Colours::white); Path k; k.addRectangle(14 + i * 17.0f, 110, 15, 52); g.fillPath(k, t); }
    }
    void refresh(int p) {
        const char* label[] = { "LEFT", "RH 1", "RH 2" };
        const auto names = e.presets();
        partName[p] = e.vst[p] ? e.vst[p]->getName() : isPositiveAndBelow(inst[p], names.size()) ? names[inst[p]] : String("Piano");
        partB[p]->setButtonText(label[p]);
    }
    void setInstrument(int p, int index) {
        const int ch[] = { 3, 0, 4 };
        inst[p] = index; e.setPreset(ch[p], index); refresh(p);
    }
    void pickInstrument(int p) {
        if (list && listPart == p) { list.reset(); return; }
        const auto a = partB[p]->getBounds();
        openList(p, { jmin(a.getCentreX() - 130, 1898 - 260), a.getBottom() + 4, 260, 430 });
    }
    static File pictures() { auto d = File::getSpecialLocation(File::userDocumentsDirectory).getChildFile("PC Arranger Gambar"); d.createDirectory(); return d; }
    static File pictureFile(const String& n) { return pictures().getChildFile(File::createLegalFileName(n.toLowerCase()) + ".png"); }
    static bool importPicture(const File& from, const File& to) {
        auto quoted = [](const File& x) { return "'" + x.getFullPathName().replace("'", "''") + "'"; };
        const String script = "Add-Type -AssemblyName PresentationCore; $i=[IO.File]::OpenRead(" + quoted(from) + "); "
            "$d=[Windows.Media.Imaging.BitmapDecoder]::Create($i,'None','OnLoad'); $e=New-Object Windows.Media.Imaging.PngBitmapEncoder; "
            "$e.Frames.Add($d.Frames[0]); $o=[IO.File]::Create(" + quoted(to) + "); $e.Save($o); $o.Close(); $i.Close()";
        ChildProcess c;
        return c.start(StringArray { "powershell", "-NoProfile", "-WindowStyle", "Hidden", "-Command", script })
            && c.waitForProcessToFinish(15000) && c.getExitCode() == 0;
    }
    String bankKey(int i) const { return "bank_" + setTag() + String(i + 1); }
    void pictureMenu(const String& name, String key = {}) {
        if (key.isEmpty()) key = name;
        shownName = name; pictureFor = "?";
        PopupMenu m;
        m.addSectionHeader(name);
        m.addItem("Ganti gambar...", [this, key] { choose(pictures(), "*", false, [this, key](File src) {
            message = importPicture(src, pictureFile(key)) ? "Gambar disimpan" : "Format gambar tidak bisa dibaca";
            ImageCache::releaseUnusedImages(); pictureFor = "?"; }); });
        m.addItem("Hapus gambar", [this, key] { pictureFile(key).deleteFile(); pictureFor = "?"; });
        m.showMenuAsync({});
    }
    void spectrum() {
        std::vector<std::complex<float>> x(2048);
        const int start = e.ringPos;
        for (int i = 0; i < 2048; ++i) x[i] = e.ring[(start + i) % 2048] * (0.5f - 0.5f * std::cos(MathConstants<float>::twoPi * i / 2047));
        for (int i = 1, j = 0; i < 2048; ++i) { int bit = 1024; for (; j & bit; bit >>= 1) j ^= bit; j ^= bit; if (i < j) std::swap(x[i], x[j]); }
        for (int len = 2; len <= 2048; len <<= 1) {
            const auto step = std::polar(1.0f, -MathConstants<float>::twoPi / len);
            for (int i = 0; i < 2048; i += len) { std::complex<float> w(1); for (int j = 0; j < len / 2; ++j, w *= step) {
                const auto a = x[i + j], b = x[i + j + len / 2] * w; x[i + j] = a + b; x[i + j + len / 2] = a - b; } }
        }
        for (int k = 0, lo = 2; k < numBars; ++k) {
            const int hi = jmax(lo + 1, (int) (2.0f * std::pow(350.0f, (k + 1) / (float) numBars)));
            float peak = 0; for (int b = lo; b < hi; ++b) peak = jmax(peak, std::abs(x[b]) / 512.0f);
            const float level = jlimit(0.0f, 1.0f, (Decibels::gainToDecibels(peak) + 60.0f) / 60.0f);
            bars[k] = jmax(level, bars[k] - 0.05f);
            lo = hi;
        }
    }
    void unmute(int p) { e.power(p, true); if (faders[p]->getValue() <= -26) faders[p]->setValue(0); }
    StringArray plugins() { return vst3.searchPathsForPlugins(vst3.getDefaultLocationsToSearch(), true, false); }
    static File vstFile(const String& path) { return keep("PCASwam" + String::toHexString(path.hashCode64()) + ".txt"); }
    static String stateOf(AudioPluginInstance& v) { MemoryBlock m; v.getStateInformation(m); return m.toBase64Encoding(); }
    static String keyOf(int p, const String& path, const String& state) { return String(p) + path + String::toHexString(state.hashCode64()); }
    AudioPluginInstance* fetch(int p, const String& path, const String& state) {
        const String key = keyOf(p, path, state);
        if (pool.count(key)) return pool[key].get();
        const Stopwatch sw("VST tangan " + File(path).getFileNameWithoutExtension());
        AudioPluginFormatManager fm; fm.addFormat(new VST3PluginFormat());
        String error = "bukan VST3 instrumen";
        PluginDescription d;
        if (describe(vst3, path, d)) {
            if (auto v = fm.createPluginInstance(d, e.sampleRate(), e.block, error)) {
                MemoryBlock m; if (state.isNotEmpty() && m.fromBase64Encoding(state)) v->setStateInformation(m.getData(), (int) m.getSize());
                v->prepareToPlay(e.sampleRate(), e.block);
                return (pool[key] = std::move(v)).get();
            }
            descFile(path).deleteFile();
        }
        message = "Gagal memuat VST: " + error; return nullptr;
    }
    void use(int p, AudioPluginInstance* v, const String& path) {
        editor[p].reset(); e.learning[p] = false; vstPath[p] = v ? path : String(); e.setVst(p, v); refresh(p); saveSession();
    }
    bool loadVst(int p, const String& path) {
        StringArray saved; saved.addLines(vstFile(path).loadFileAsString());
        const bool has = saved.size() >= 5;
        auto* v = fetch(p, path, has ? saved[4] : String());
        if (v == nullptr) return false;
        locked[p] = has;
        e.exprCC[p] = savedExpr(path, has ? saved[0].getIntValue() : -1); locked[p] = e.exprCC[p] >= 0;
        e.wire[p][0] = has ? saved[1].getIntValue() : 0; e.wire[p][1] = has ? saved[2].getIntValue() : 1;
        e.exprVal[p] = 100; e.moved[p] = false;   // selalu mulai dari 100
        for (int i = 0; i < 2; ++i) e.vfxAmt[p][i] = saved.size() >= 7 ? saved[5 + i].getFloatValue() : 0.0f;
        bankPic.clear(); lastBank = -1; use(p, v, path); unmute(p); saveSession();
        if (saved.size() >= 8) e.vfxAmt[p][2] = saved[7].getFloatValue(); message = "VST aktif: " + v->getName(); return true;
    }
    // ---- sesi terakhir: dipasang lagi saat aplikasi dibuka ----
    void saveSession() {
        if (restoring) return;
        StringArray v { String(lastBank), String(bankSet) };
        for (int p = 0; p < 3; ++p) { v.add(vstPath[p]); v.add(e.on[p] ? "1" : "0"); }
        v.add(String(e.trans.load()));
        keep("PCASession.txt").replaceWithText(v.joinIntoString("\n"));
    }
    void restoreSession() {
        const Stopwatch sw("sesi terakhir (bank + VST tangan)");
        StringArray v; v.addLines(keep("PCASession.txt").loadFileAsString());
        if (v.size() < 8) return;
        restoring = true;
        if (v.size() >= 9) e.trans = v[8].getIntValue();
        const int b = v[0].getIntValue();
        if (isPositiveAndBelow(b, 16) && v[1].getIntValue() == bankSet) { select(b); bank(b); }
        else for (int p = 0; p < 3; ++p) if (v[2 + p * 2].isNotEmpty() && File(v[2 + p * 2]).exists()) {
            if (loadVst(p, v[2 + p * 2])) e.power(p, v[3 + p * 2] == "1");
        }
        restoring = false; saveSession();
    }
    // VST bank lain dimuat satu per satu di belakang, supaya aplikasi sudah bisa dimainkan
    void warmBanks() {
        warmList.clear(); warmPos = 0;
        for (int i = 0; i < 16; ++i) {
            StringArray v; v.addLines(bankFile(i).loadFileAsString());
            if (v.size() >= 28) for (int p = 0; p < 3; ++p) if (v[10 + p * 6].isNotEmpty()) warmList.push_back({ p, v[10 + p * 6], v[11 + p * 6] });
        }
        warmer.f = [this] {
            if (e.playing) return;   // jangan memuat VST saat sedang main
            while (warmPos < warmList.size() && pool.count(keyOf(warmList[warmPos].p, warmList[warmPos].path, warmList[warmPos].state))) ++warmPos;
            if (warmPos < warmList.size()) {
                const auto& w = warmList[warmPos++];
                message = "Sudah bisa dimainkan. Memuat bank lain: " + File(w.path).getFileNameWithoutExtension();
                fetch(w.p, w.path, w.state); return;
            }
            warmer.stopTimer(); message = "Siap";   // VST style dimuat saat style dipakai
        };
        warmer.startTimer(1500);   // beri jeda supaya layar tetap responsif
    }
    void saveVstFile(int p) {
        StringArray v { String(e.exprCC[p].load()), String(e.wire[p][0].load()), String(e.wire[p][1].load()), String(e.exprVal[p].load()), stateOf(*e.vst[p]), String(e.vfxAmt[p][0].load()), String(e.vfxAmt[p][1].load()), String(e.vfxAmt[p][2].load()) };
        vstFile(vstPath[p]).replaceWithText(v.joinIntoString("\n"));
    }
    // MIDI learn di dalam SWAM tersimpan di state plugin: simpan otomatis saat ditutup
    void persistSwam() {
        for (int p = 0; p < 3; ++p) if (e.vst[p] && e.swam[p]) {
            saveVstFile(p);
            if (bankPic.isEmpty()) continue;
            const auto f = keep("PCABank3_" + bankPic.substring(5) + ".txt");
            StringArray v; v.addLines(f.loadFileAsString());
            if (v.size() >= 28 && v[10 + p * 6] == vstPath[p]) { v.set(11 + p * 6, stateOf(*e.vst[p])); f.replaceWithText(v.joinIntoString("\n")); }
        }
    }
    void removeVst(int p) { bankPic.clear(); lastBank = -1; use(p, nullptr, {}); }
    void editVst(int p) {
        touched.insert(e.vst[p]);
        if (!editor[p]) {
            editor[p] = std::make_unique<PluginWindow>(*e.vst[p], e.wire[p], e.vfxAmt[p]);
            editor[p]->save.onClick = [this, p] {
                saveVstFile(p);
                locked[p] = true; e.learning[p] = false; message = "VST tersimpan";
            };
            editor[p]->learn.onClick = [this, p] {
                if (!ModifierKeys::currentModifiers.isShiftDown() && locked[p]) return;
                locked[p] = false; e.learning[p] = true; };
        }
        editor[p]->setVisible(true); stayAbove(*editor[p], *this); editor[p]->toFront(true);
    }
    static Rectangle<int> bankRect(int i) { return { 1050 + (i % 8) * 106, 408 + (i / 8) * 60, 104, 57 }; }
    // Bank 1 memakai nama file lama supaya simpanan yang sudah ada tetap terbaca.
    String setTag() const { return bankSet == 0 ? String() : "S" + String(bankSet + 1) + "_"; }
    File bankFile(int i) const { return keep("PCABank3_" + setTag() + String(i + 1) + ".txt"); }
    File nameFile(int i) const { return keep("PCABankName_" + setTag() + String(i + 1) + ".txt"); }
    File titleFile() const { return keep("PCABankTitle_" + String(bankSet + 1) + ".txt"); }
    void showTitle() {
        const auto t = titleFile().loadFileAsString();
        bankTitle->setText(t.isNotEmpty() ? t : "Bank " + String(bankSet + 1), dontSendNotification);
    }
    void changeBankSet(int step) {
        bankSet = (bankSet + step + numBankSets) % numBankSets;
        file("PCABankSet.txt").replaceWithText(String(bankSet));
        saving = false; showTitle();
        for (int i = 0; i < 16; ++i) bankLabel(i);
        select(0); warmBanks();
        message = bankTitle->getText();
    }
    void saveBank() {
        const auto text = "Simpan setting sekarang ke memori " + String(current + 1) + " di " + bankTitle->getText() + "?";
        AlertWindow::showAsync(MessageBoxOptions::makeOptionsOkCancel(MessageBoxIconType::QuestionIcon, "Simpan Bank", text, "Simpan", "Batal", this),
            [this](int ok) { if (ok == 1) { titleFile().replaceWithText(bankTitle->getText()); store(current); } });
    }
    void bankLabel(int i) { const auto n = nameFile(i).loadFileAsString(); bankB[i]->setButtonText(String(i + 1) + (n.isEmpty() ? String() : "\n" + n)); }
    void select(int i) {
        current = i;
        for (int b = 0; b < 16; ++b) bankB[b]->setToggleState(b == i, dontSendNotification);
        nameBox->setText(nameFile(i).loadFileAsString(), dontSendNotification);
    }
    void toggleList() { if (list) list.reset(); else openList(1, { 1050, 566, 360, 340 }); }
    void openList(int part, Rectangle<int> area) {
        listPart = part;
        const int width = area.getWidth() - 18;
        list = std::make_unique<Viewport>();
        auto* holder = new Sheet();
        int rows = 0;
        auto row = [&](const String& name, std::function<bool()> pick) {
            auto* c = new Chip(); c->setButtonText(name); c->setBounds(0, rows++ * 34, width, 32); holder->addAndMakeVisible(c);
            c->onClick = [this, pick, name] { pick(); shownName.clear(); };
            c->right = [this, name] { pictureMenu(name); };
            c->moving = [this, name](juce::Point<int> screen) {
                const auto at = getLocalPoint(nullptr, screen);
                if (list) list->setAlpha(0.2f);   // supaya bank di belakang daftar terlihat
                ghost.setText(String::fromUTF8("\xe2\x86\x96 ") + name, dontSendNotification);
                ghost.setBounds(at.x, at.y, 260, 30); ghost.setVisible(true); ghost.toFront(false);
                for (int b = 0; b < 16; ++b) bankB[b]->setToggleState(bankRect(b).contains(at), dontSendNotification);
            };
            c->dropped = [this, pick, name](juce::Point<int> screen) {
                ghost.setVisible(false);
                if (list) list->setAlpha(1.0f);
                const auto at = getLocalPoint(nullptr, screen);
                for (int b = 0; b < 16; ++b) if (bankRect(b).contains(at) && pick()) { nameFile(b).replaceWithText(name); pictureFile(bankKey(b)).deleteFile(); store(b); bankLabel(b); select(b); }
            };
        };
        for (auto& path : plugins()) row(File(path).getFileNameWithoutExtension(), [this, part, path] { return loadVst(part, path); });
        const auto names = e.presets();
        for (int i = 0; i < names.size(); ++i) row(names[i], [this, part, i] { removeVst(part); setInstrument(part, i); unmute(part); return true; });
        holder->setSize(width, jmax(34, rows * 34));
        list->setViewedComponent(holder, true); addAndMakeVisible(*list); list->setBounds(area);
    }
    void store(int i) {
        StringArray v { String(inst[0]), String(inst[1]), String(inst[2]), String(e.tempo.load()), String(e.split.load()), String(e.trans.load()), String(e.oct.load()) };
        for (int p = 0; p < 3; ++p) v.add(e.on[p] ? "1" : "0");
        for (int p = 0; p < 3; ++p) {
            const String state = e.vst[p] ? stateOf(*e.vst[p]) : String("-");
            if (e.vst[p]) for (auto it = pool.begin(); it != pool.end(); ++it) if (it->second.get() == e.vst[p]) {
                const String key = keyOf(p, vstPath[p], state);
                if (!pool.count(key)) { auto keep = std::move(it->second); pool.erase(it); pool[key] = std::move(keep); touched.erase(e.vst[p]); }
                break;
            }
            v.add(vstPath[p]); v.add(state);
            v.add(String(e.exprCC[p].load())); v.add(String(e.wire[p][0].load())); v.add(String(e.wire[p][1].load())); v.add(String(e.exprVal[p].load()));
        }
        for (int p = 0; p < 3; ++p) for (int k = 0; k < 2; ++k) v.add(String(e.vfxAmt[p][k].load()));
        for (int p = 0; p < 3; ++p) v.add(String(e.vfxAmt[p][2].load()));
        bankFile(i).replaceWithText(v.joinIntoString("\n"));
        bankPic = bankKey(i); lastBank = i; e.trillBank = i == 10 || nameFile(i).loadFileAsString().containsIgnoreCase("mandolin"); shownName.clear();
        warmBanks();
        if (nameFile(i).loadFileAsString().isEmpty()) nameFile(i).replaceWithText(partName[1]);
        bankLabel(i); select(i);
        saving = false; message = "Tersimpan di bank " + String(i + 1);
    }
    // Nama, huruf, dan audio loop pad disimpan per style
    String padStyle = "?"; float padFont = 12.0f; String padName[4]; File padAudio[4]; std::unique_ptr<FileChooser> padChooser;
    File padExtraFile() const { return File::getSpecialLocation(File::userDocumentsDirectory).getChildFile("V Arranger/Instrument/PadExtra/" + String::toHexString(padStyle.hashCode64()) + ".xml"); }
    void savePadExtra() {
        XmlElement x("PADS"); x.setAttribute("font", padFont);
        for (int i = 0; i < 4; ++i) { auto* c = x.createNewChildElement("P"); c->setAttribute("name", padName[i]); c->setAttribute("file", padAudio[i].getFullPathName()); c->setAttribute("vol", e.loop[i].gain); c->setAttribute("beats", e.loop[i].beats); }
        padExtraFile().getParentDirectory().createDirectory(); x.writeTo(padExtraFile());
    }
    bool loadLoop(int i, const File& f) {
        AudioFormatManager fm; fm.registerBasicFormats(); AudioBuffer<float> b;
        std::unique_ptr<AudioFormatReader> r(f.existsAsFile() ? fm.createReaderFor(f) : nullptr);
        if (r && r->lengthInSamples > 0 && r->lengthInSamples < r->sampleRate * 120) { b.setSize((int) r->numChannels, (int) r->lengthInSamples); r->read(&b, 0, b.getNumSamples(), 0, true, true); }
        const double secs = r ? b.getNumSamples() / r->sampleRate : 0.0;
        double beats = 4; while (beats < 64 && secs * e.tempo / 60.0 > beats * 1.414) beats *= 2;   // tebak 1, 2, 4, 8 bar
        e.setLoop(i, std::move(b), beats); auto& x = e.loop[i];
        padAudio[i] = x.buf.getNumSamples() > 0 ? f : File();
        return x.buf.getNumSamples() > 0;
    }
    void refreshPads() {
        if (padStyle != styleSel.getFullPathName()) {
            padStyle = styleSel.getFullPathName(); const auto x = parseXML(padExtraFile());
            padFont = x ? (float) x->getDoubleAttribute("font", 12.0) : 12.0f;
            auto* c = x ? x->getFirstChildElement() : nullptr;
            for (int i = 0; i < 4; ++i) {
                padName[i] = c ? c->getStringAttribute("name") : String();
                loadLoop(i, c && c->getStringAttribute("file").isNotEmpty() ? File(c->getStringAttribute("file")) : File());
                e.loop[i].gain = c ? (float) c->getDoubleAttribute("vol", 0.8) : 0.8f;
                if (c) { e.loop[i].beats = c->getDoubleAttribute("beats", e.loop[i].beats); c = c->getNextElement(); }
            }
        }
        for (int i = 0; i < 4; ++i) {
            const auto t = padName[i].isNotEmpty() ? padName[i] : "PAD " + String(i + 1);
            auto apply = [&](TextButton& b) { b.getProperties().set("fs", padFont); b.setButtonText(t); b.repaint(); };
            if (padBtn[i]->getButtonText() != t || (float) padBtn[i]->getProperties().getWithDefault("fs", 0) != padFont) apply(*padBtn[i]);
            if (maker) {
                maker->padTitle[i] = padName[i];
                if (maker->padB[i].getButtonText() != t || (float) maker->padB[i].getProperties().getWithDefault("fs", 0) != padFont) apply(maker->padB[i]);
                if (!maker->padItems) { maker->padItems = [this](PopupMenu& m, int p) { padMenu(m, p); }; maker->loopPlay = [this](int p) { return e.toggleLoop(p); }; }
            }
        }
    }
    void padMenu(PopupMenu& m, int i) {
        m.addSeparator();
        m.addItem("Ganti nama pad...", [this, i] {
            auto* w = new AlertWindow("Nama PAD " + String(i + 1), {}, MessageBoxIconType::NoIcon);
            w->addTextEditor("n", padName[i]); w->addButton("OK", 1, KeyPress(KeyPress::returnKey)); w->addButton("Batal", 0);
            w->enterModalState(true, ModalCallbackFunction::create([this, i, w](int ok) { if (ok) { padName[i] = w->getTextEditorContents("n").trim(); savePadExtra(); } }), true);
        });
        PopupMenu f; for (int z : { 9, 10, 11, 12, 14 }) f.addItem(String(z), true, (int) padFont == z, [this, z] { padFont = (float) z; savePadExtra(); });
        m.addSubMenu("Ukuran huruf pad", f);
        m.addItem("Insert audio loop...", [this, i] {
            padChooser = std::make_unique<FileChooser>("Pilih audio loop", File::getSpecialLocation(File::userHomeDirectory).getChildFile("Downloads"), "*.wav;*.mp3;*.aif;*.aiff;*.flac;*.ogg");
            padChooser->launchAsync(FileBrowserComponent::openMode | FileBrowserComponent::canSelectFiles, [this, i](const FileChooser& c) {
                if (c.getResult() == File()) return;
                if (loadLoop(i, c.getResult())) savePadExtra(); else message = "Audio tidak bisa dibaca (maksimal 2 menit)";
            });
        });
        if (e.loop[i].buf.getNumSamples() == 0) return;
        PopupMenu b; for (int n : { 1, 2, 4, 8, 16 }) b.addItem(String(n) + " bar", true, e.loop[i].beats == n * 4, [this, i, n] { e.loop[i].beats = n * 4; savePadExtra(); });
        m.addSubMenu("Panjang loop (sinkron tempo)", b);
        m.addItem("Volume loop...", [this, i] {
            auto s = std::make_unique<Slider>(Slider::LinearVertical, Slider::TextBoxBelow);
            s->setRange(0, 150, 1); s->setValue(e.loop[i].gain * 100, dontSendNotification); s->setSize(70, 180);
            s->onValueChange = [this, i, p = s.get()] { e.loop[i].gain = (float) p->getValue() / 100.0f; };
            s->onDragEnd = [this] { savePadExtra(); };
            CallOutBox::launchAsynchronously(std::move(s), padBtn[i]->isShowing() ? padBtn[i]->getScreenBounds() : maker->padB[i].getScreenBounds(), nullptr);
        });
        m.addItem("Hapus audio loop", [this, i] { loadLoop(i, File()); savePadExtra(); });
    }
    void bank(int i) {
        if (saving) { store(i); return; }
        StringArray v; v.addLines(bankFile(i).loadFileAsString());
        if (v.size() < 28) { message = "Bank kosong"; return; }
        lastBank = i; e.trillBank = i == 10 || nameFile(i).loadFileAsString().containsIgnoreCase("mandolin"); e.trillAmt = 0;   // diingat untuk sesi berikutnya
        bankPic = bankKey(i); shownName.clear();
        for (int p = 0; p < 3; ++p) {
            const int at = 10 + p * 6;
            e.exprCC[p] = v[at + 2].getIntValue(); e.wire[p][0] = v[at + 3].getIntValue(); e.wire[p][1] = v[at + 4].getIntValue();
            if (v[at].isNotEmpty()) e.exprCC[p] = savedExpr(v[at], e.exprCC[p].load());
            e.exprVal[p] = 100; e.moved[p] = false;   // selalu mulai dari 100
            locked[p] = e.exprCC[p] >= 0;
            auto* next = v[at].isEmpty() ? nullptr : fetch(p, v[at], v[at + 1]);
            if (next != nullptr && touched.erase(next) > 0) {   // kembalikan suara yang tersimpan di bank ini
                MemoryBlock m; if (m.fromBase64Encoding(v[at + 1])) next->setStateInformation(m.getData(), (int) m.getSize());
            }
            if (next != e.vst[p]) use(p, next, v[at]);
            else if (next != nullptr && editor[p] && editor[p]->isVisible()) touched.insert(next);
            e.sendExpr(p);
            setInstrument(p, v[p].getIntValue()); e.power(p, v[7 + p] == "1");
        }
        for (int p = 0; p < 3; ++p) for (int k = 0; k < 2; ++k) { const float a = v[28 + p * 2 + k].getFloatValue(); if (a != e.vfxAmt[p][k]) e.clearFx(p); e.vfxAmt[p][k] = a; }
        if (v.size() >= 37) for (int p = 0; p < 3; ++p) e.vfxAmt[p][2] = v[34 + p].getFloatValue();
        e.split = v[4].getIntValue(); e.oct = v[6].getIntValue();
        saveSession();
    }
    void choose(const File& start, const String& pattern, bool save, std::function<void(File)> done) {
        chooser = std::make_unique<FileChooser>("Pilih file", start, pattern);
        const int flags = FileBrowserComponent::canSelectFiles
            | (save ? FileBrowserComponent::saveMode | FileBrowserComponent::warnAboutOverwriting : FileBrowserComponent::openMode);
        chooser->launchAsync(flags, [done](const FileChooser& c) { if (c.getResult() != File()) done(c.getResult()); });
    }
    void timerCallback() override {
        const char* types[] = { "", "m", "7", "m7", "maj7" };
        const char* roots[] = { "C", "C#", "D", "Eb", "E", "F", "F#", "G", "Ab", "A", "Bb", "B" };
        info = String(e.playing ? "PLAY" : "STOP") + "  |  " + (e.trillBank ? "THRILL siap, wheel " + String(e.trillAmt) + "  |  " : String()) + (isLive() ? StyleCreator::secName(maker->liveSec) : String(sectionNames[e.section])) + "  |  " + roots[e.root] + types[e.type] + (e.bassNote >= 0 && e.bassNote != e.root ? "/" + String(roots[e.bassNote]) : String()) + "  |  " + message;
        acmp->setToggleState(e.acmp, dontSendNotification);
        for (int i = 0; i < 4; ++i) padBtn[i]->setButtonText(maker ? maker->padLabel(i) : "PAD " + String(i + 1));
        syncA->setToggleState(e.syncStart && !e.playing, dontSendNotification);
        syncB->setToggleState(e.syncStop, dontSendNotification);
        refreshPads();
        play->setToggleState(e.playing, dontSendNotification);
        saveB->setToggleState(saving, dontSendNotification);
        for (int i = 0; i < 25; ++i) {
            const int k = i == 0 ? Intro : i == 8 ? MainA : i == 9 ? MainB : i == 16 ? Fill : i == 21 ? Ending : -1;
            partsB[i]->setToggleState(isLive() ? i == maker->liveSec : k == e.section, dontSendNotification);
        }
        int target = -1;   // tombol section tujuan
        if (isLive()) target = maker->liveTarget();
        else {
            const int cur = e.section, want = e.pending;
            const int t = want >= 0 ? want : cur == Intro || cur == Fill ? (int) MainA : -1;
            if (t != cur) target = t == Intro ? 0 : t == MainA ? 8 : t == MainB ? 9 : t == Fill ? 16 : t == Ending ? 21 : -1;
        }
        const int phase = (Time::getMillisecondCounter() / 250) % 2 == 0 ? 1 : 2;
        for (int i = 0; i < 25; ++i)
            if (auto* lampB = dynamic_cast<LampButton*>(partsB[i])) lampB->blink = i == target ? phase : 0;
        const int v = e.section == MainB ? 1 : 0;
        if (v != shown) {
            shown = v;
            for (int r = 0; r < 3; ++r)
                for (int n = 0; n < 16; ++n) grid[r][n]->setToggleState(e.drum[v][r][n], dontSendNotification);
        }
        spectrum();
        auto* focused = Component::getCurrentlyFocusedComponent();
        if (isShowing() && (focused == nullptr || focused->isParentOf(this)) && Process::isForegroundProcess()
            && getPeer() != nullptr && getPeer()->isFocused()) grabKeyboardFocus();
        for (int p = 0; p < 3; ++p) {   // hasil MIDI learn langsung disimpan
            if (e.learning[p]) wasLearning[p] = true;
            else if (wasLearning[p]) {
                wasLearning[p] = false; const int cc = e.exprCC[p];
                if (cc >= 0 && e.vst[p]) { const auto f = exprFile(vstPath[p]); f.getParentDirectory().createDirectory(); f.replaceWithText(String(cc)); if (sharedSwam(vstPath[p])) swamExprFile().replaceWithText(String(cc)); locked[p] = true; e.relearn(e.vst[p]->getName(), cc); }
            }
        }
        for (int p = 0; p < 3; ++p) {   // level diubah dari jendela EDIT VST atau dari bank
            const float db = e.vfxAmt[p][2];
            if (db != shownLevel[p]) { shownLevel[p] = db; faders[p]->setValue(db, dontSendNotification); const int ch[] = { 3, 0, 4 }; e.setVolume(ch[p], db); }
        }
        for (int p = 0; p < 3; ++p) if (editor[p]) {
            const String cc = e.exprCC[p] < 0 ? String("-") : String(e.exprCC[p].load());
            editor[p]->body->sync();
            editor[p]->learn.setButtonText(e.learning[p] ? String("Gerakkan expression...") : locked[p] ? "Expression CC " + cc + " TERKUNCI (Shift+klik: ubah)" : "MIDI LEARN Expression (CC " + cc + ")");
        }
        for (int p = 0; p < 3; ++p) partB[p]->setToggleState(e.on[p], dontSendNotification);
        keyboard.repaint();
        repaint();
    }
};

class Main : public Component {
public:
    Main() {
        setLookAndFeel(&look);
        canvas = std::make_unique<Canvas>(e, dm);
        canvas->setOpaque(true);
        addAndMakeVisible(*canvas);
        setOpaque(true);
        setSize(1240, 595);
    }
    void paint(Graphics& g) override { g.fillAll(Colour(skin().bg)); }
    // jendela digambar dulu, baru audio, SoundFont, dan VST dimuat
    void paintOverChildren(Graphics&) override {
        if (started) return;
        started = true;
        Component::SafePointer<Main> safe(this);
        Timer::callAfterDelay(300, [safe] { if (auto* m = safe.getComponent()) m->startSound(); });
    }
    ~Main() override {
        if (auto xml = dm.createStateXml()) xml->writeTo(settings());
        dm.removeAudioCallback(&e); dm.removeMidiInputDeviceCallback({}, &e.collector);
        canvas.reset(); setLookAndFeel(nullptr);
    }
    void saveAll() {   // simpan semua sebelum aplikasi ditutup
        if (auto xml = dm.createStateXml()) xml->writeTo(settings());
        dm.removeAudioCallback(&e); dm.removeMidiInputDeviceCallback({}, &e.collector);
        dm.closeAudioDevice();
        canvas->saveAll();
    }
    void resized() override { canvas->setTransform(AffineTransform::scale(getWidth() / 1900.0f, getHeight() / 912.0f)); }
private:
    void startSound() {
        const Stopwatch sw("audio, MIDI, SoundFont, sesi (total)");
        auto xml = parseXML(settings());
        dm.initialise(0, 2, xml.get(), true);
        for (auto& d : MidiInput::getAvailableDevices())   // hanya "LKMK3 MIDI" dan "MIDIIN2 (LKMK3 MIDI)"
            dm.setMidiInputDeviceEnabled(d.identifier, d.name.containsIgnoreCase("LKMK3 MIDI"));
        dm.addMidiInputDeviceCallback({}, &e.collector);
        dm.addAudioCallback(&e);
        canvas->loadSounds();
    }
    static File settings() { return File::getSpecialLocation(File::userApplicationDataDirectory).getChildFile("PCAAudio.xml"); }
    bool started = false;
    Silver look;
    Engine e;
    AudioDeviceManager dm;
    std::unique_ptr<Canvas> canvas;
};

// Ikon: huruf V hitam dengan cahaya putih tipis, di dalam lingkaran abu-abu
static Image appIcon() {
    Image img(Image::ARGB, 256, 256, true, SoftwareImageType());
    {
        Graphics g(img);
        g.setColour(Colour(0xff8a8d91)); g.fillEllipse(4.0f, 4.0f, 248.0f, 248.0f);
        Path v;
        v.startNewSubPath(56, 64); v.lineTo(96, 64); v.lineTo(128, 154); v.lineTo(160, 64);
        v.lineTo(200, 64); v.lineTo(147, 200); v.lineTo(109, 200); v.closeSubPath();
        for (float w : { 18.0f, 14.0f, 10.0f, 6.0f }) { g.setColour(Colours::white.withAlpha(w > 8.0f ? 0.18f : 0.7f)); g.strokePath(v, PathStrokeType(w, PathStrokeType::curved)); }
        g.setColour(Colours::black); g.fillPath(v);
    }
    return img;
}

// Menyalin exe ke tempat tetap, lalu membuat shortcut "V Arranger" berikon di desktop dan Start Menu
static void makeShortcut() {
   #if JUCE_WINDOWS
    const auto exe = File::getSpecialLocation(File::currentExecutableFile);
    const auto dir = File::getSpecialLocation(File::windowsLocalAppData).getChildFile("V Arranger");
    const auto app = dir.getChildFile("V Arranger.exe"), ico = dir.getChildFile("V Arranger.ico");
    dir.createDirectory();
    if (exe != app && (!app.existsAsFile() || exe.getLastModificationTime() > app.getLastModificationTime())) exe.copyFileTo(app);
    if (!app.existsAsFile()) return;

    MemoryOutputStream png; PNGImageFormat().writeImageToStream(appIcon(), png);
    MemoryOutputStream o;   // file .ico berisi satu gambar PNG 256x256
    o.writeShort(0); o.writeShort(1); o.writeShort(1);
    o.writeByte(0); o.writeByte(0); o.writeByte(0); o.writeByte(0); o.writeShort(1); o.writeShort(32);
    o.writeInt((int) png.getDataSize()); o.writeInt(22); o.write(png.getData(), png.getDataSize());
    ico.replaceWithData(o.getData(), o.getDataSize());

    // shortcut di Desktop dan di Start Menu (dari sini bisa disematkan ke taskbar)
    const auto desktop = File::getSpecialLocation(File::userDesktopDirectory);
    const auto startMenu = File::getSpecialLocation(File::userApplicationDataDirectory).getChildFile("Microsoft/Windows/Start Menu/Programs");
    auto q = [](const File& f) { return "'" + f.getFullPathName().replace("'", "''") + "'"; };
    String script = "$w=New-Object -ComObject WScript.Shell;";
    for (const auto& folder : { desktop, startMenu })
        script << "$s=$w.CreateShortcut(" << q(folder.getChildFile("V Arranger.lnk")) << ");$s.TargetPath=" << q(app)
               << ";$s.WorkingDirectory=" << q(dir) << ";$s.IconLocation=" << q(ico) << ";$s.Save();";
    ChildProcess ps;
    if (ps.start(StringArray { "powershell.exe", "-NoProfile", "-NonInteractive", "-Command", script }, 0)) ps.waitForProcessToFinish(8000);
   #endif
}

struct Window : DocumentWindow {
    Window() : DocumentWindow("V Arranger", Colours::black, allButtons) {
        setUsingNativeTitleBar(true);
        setContentOwned(new Main(), true);
        setBackgroundColour(Colour(skin().bg));
        setResizable(true, false);
        centreWithSize(getWidth(), getHeight());
       #if JUCE_WINDOWS
        if (auto* peer = getPeer()) peer->setCurrentRenderingEngine(0);   // renderer software: tanpa kedip putih
       #endif
        setVisible(true);
        setFullScreen(true);
        if (auto* peer = getPeer()) peer->performAnyPendingRepaintsNow();
    }
    void closeButtonPressed() override { JUCEApplication::getInstance()->systemRequestedQuit(); }
};
struct App : JUCEApplication {
    std::unique_ptr<Window> w;
    const String getApplicationName() override { return "PC Arranger Studio"; }
    const String getApplicationVersion() override { return "0.8.0"; }
    void initialise(const String&) override {
        SystemStats::setApplicationCrashHandler([](void*) {
            const auto f = File::getSpecialLocation(File::userDocumentsDirectory).getChildFile("V Arranger/crash.txt");
            f.create(); f.appendText(Time::getCurrentTime().toString(true, true) + "\n" + SystemStats::getStackBacktrace() + "\n");
        });
        w = std::make_unique<Window>();
        if (auto* peer = w->getPeer()) peer->setIcon(appIcon());
        makeShortcut();
    }
    void shutdown() override {
       #if JUCE_WINDOWS
        if (w) {
            for (int i = TopLevelWindow::getNumTopLevelWindows(); --i >= 0;) if (auto* t = TopLevelWindow::getTopLevelWindow(i)) t->setVisible(false);
            if (auto* m = dynamic_cast<Main*>(w->getContentComponent())) m->saveAll();
            TerminateProcess(GetCurrentProcess(), 0);   // Windows membebaskan memori sendiri, jauh lebih cepat
        }
       #endif
        w.reset();
    }
};
START_JUCE_APPLICATION(App)
