#include <juce_audio_utils/juce_audio_utils.h>
#define TSF_IMPLEMENTATION
#include <tsf.h>
using namespace juce;

enum Section { Intro, MainA, MainB, Fill, Ending };
static const char* sectionNames[] = { "INTRO", "MAIN A", "MAIN B", "FILL", "ENDING" };
static const int drumNotes[] = { 36, 38, 42 };     // kick, snare, hi-hat

class Engine : public AudioIODeviceCallback {
public:
    MidiMessageCollector collector;
    MidiKeyboardState keys;
    std::atomic<int> split { 60 }, trans { 0 }, oct { 0 };
    std::atomic<bool> playing { false }, acmp { true }, syncStart { true }, syncStop { false };
    std::atomic<int> section { MainA }, pending { -1 }, root { 0 }, type { 0 }, tempo { 110 };
    std::atomic<bool> drum[2][3][16] {};

    Engine() { resetPattern(); std::fill(sent, sent + 128, -1); }
    void setVolume(int ch, float db) {
        const ScopedLock l(lock);
        vol[ch] = db <= -26.0f ? 0.0f : Decibels::decibelsToGain(db);
        if (font) tsf_channel_set_volume(font, ch, vol[ch]);
    }
    void panic() {
        stop();
        const ScopedLock l(lock);
        held.clear();
        if (font) for (int c = 0; c < 10; ++c) tsf_channel_note_off_all(font, c);
    }
    void resetPattern() {
        for (int v = 0; v < 2; ++v)
            for (int n = 0; n < 16; ++n) {
                drum[v][0][n] = n % 8 == 0 || (v == 1 && n == 10);
                drum[v][1][n] = n % 8 == 4;
                drum[v][2][n] = v == 1 || n % 2 == 0;
            }
    }
    ~Engine() override { if (font) tsf_close(font); }

    bool load(const File& file) {
        MemoryBlock data;
        if (!file.loadFileAsData(data)) return false;
        auto* f = tsf_load_memory(data.getData(), (int) data.getSize());
        if (f == nullptr) return false;
        tsf_set_output(f, TSF_STEREO_UNWEAVED, (int) rate, -6.0f);
        tsf_set_max_voices(f, 256);
        tsf_channel_set_presetnumber(f, 0, 0, 0);
        tsf_channel_set_presetnumber(f, 1, 33, 0);
        tsf_channel_set_presetnumber(f, 2, 4, 0);
        tsf_channel_set_presetnumber(f, 9, 0, 1);
        tsf_channel_set_presetnumber(f, 3, 48, 0);
        tsf_channel_set_presetnumber(f, 4, 48, 0);
        tsf* old;
        { const ScopedLock l(lock); old = font; font = f; }
        if (old) tsf_close(old);
        for (int c = 0; c < 10; ++c) setVolume(c, vol[c] > 0 ? Decibels::gainToDecibels(vol[c]) : -26.0f);
        return true;
    }
    void setSound(int program) { const ScopedLock l(lock); if (font) tsf_channel_set_presetnumber(font, 0, program, 0); }
    void start() { const ScopedLock l(lock); step = 0; wait = 0; playing = true; }
    void stop()  { const ScopedLock l(lock); playing = false; pending = -1; release(); if (section == Intro || section == Ending || section == Fill) section = MainA; }

    void audioDeviceAboutToStart(AudioIODevice* d) override {
        const ScopedLock l(lock);
        rate = d->getCurrentSampleRate();
        collector.reset(rate);
        tmp.resize(16384);
        if (font) tsf_set_output(font, TSF_STEREO_UNWEAVED, (int) rate, -6.0f);
    }
    void audioDeviceStopped() override {}

    void audioDeviceIOCallbackWithContext(const float* const*, int, float* const* out, int chans, int n,
                                          const AudioIODeviceCallbackContext&) override {
        for (int c = 0; c < chans; ++c) FloatVectorOperations::clear(out[c], n);
        MidiBuffer midi;
        collector.removeNextBlockOfMessages(midi, n);
        keys.processNextMidiBuffer(midi, 0, n, true);
        const ScopedLock l(lock);
        for (const auto meta : midi) handle(meta.getMessage());
        if (font == nullptr || chans < 1) return;
        for (int done = 0; done < n;) {
            if (playing && wait <= 0) tick();
            int len = jmin(n - done, 4096);
            if (playing) len = jmin(len, jmax(1, (int) std::ceil(wait)));
            tsf_render_float(font, tmp.data(), len, 0);
            FloatVectorOperations::copy(out[0] + done, tmp.data(), len);
            if (chans > 1) FloatVectorOperations::copy(out[1] + done, tmp.data() + len, len);
            if (playing) wait -= len;
            done += len;
        }
    }

private:
    CriticalSection lock;
    tsf* font = nullptr;
    double rate = 44100, wait = 0;
    int step = 0, bass = -1, sent[128];
    float vol[10] { 1, 1, 1, 0, 0, 1, 1, 1, 1, 1 };
    Array<int> chordOn, held;
    std::vector<float> tmp;

    void note(int ch, int key, float vel) { if (font) tsf_channel_note_on(font, ch, key, vel); }
    void off(int ch, int key) { if (font) tsf_channel_note_off(font, ch, key); }
    void release() {
        if (bass >= 0) off(1, bass);
        for (int k : chordOn) off(2, k);
        chordOn.clearQuick(); bass = -1;
    }
    void handle(const MidiMessage& m) {
        const int k = m.getNoteNumber();
        if (m.isNoteOn()) {
            if (k < split) {
                note(acmp ? 3 : 0, k, m.getFloatVelocity());
                if (acmp) { held.addIfNotAlreadyThere(k); detect(); }
            } else {
                sent[k] = jlimit(0, 127, k + trans + 12 * oct);
                note(0, sent[k], m.getFloatVelocity());
                note(4, sent[k], m.getFloatVelocity());
            }
        } else if (m.isNoteOff()) {
            if (sent[k] >= 0) { off(0, sent[k]); off(4, sent[k]); sent[k] = -1; }
            else { off(0, k); off(3, k); }
            if (held.contains(k)) {
                held.removeFirstMatchingValue(k);
                if (held.isEmpty() && syncStop && playing) { stop(); syncStart = true; }
            }
        } else if (font && m.isController()) tsf_channel_midi_control(font, 0, m.getControllerNumber(), m.getControllerValue());
        else if (font && m.isPitchWheel()) tsf_channel_set_pitchwheel(font, 0, m.getPitchWheelValue());
    }
    void detect() {
        if (held.size() < 3) return;
        int mask = 0;
        for (int k : held) mask |= 1 << (k % 12);
        const int shapes[] = { 0x091, 0x089, 0x491, 0x489, 0x891 };  // maj min 7 m7 maj7
        for (int t = 0; t < 5; ++t)
            for (int r = 0; r < 12; ++r)
                if ((((shapes[t] << r) | (shapes[t] >> (12 - r))) & 0xfff) == mask) {
                    root = r; type = t;
                    if (syncStart && !playing) start();
                    return;
                }
    }
    void tick() {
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
            bass = 36 + (root + trans + 12) % 12 + (step % 8 == 0 ? 0 : 7);
            note(1, bass, 0.85f);
            for (int i : { 0, third, 7, type == 4 ? 11 : (type >= 2 ? 10 : 12) }) {
                chordOn.add(55 + (root + i + 5 + trans + 12) % 12);
                note(2, chordOn.getLast(), 0.5f);
            }
        }
        ++step;
        wait += rate * 15.0 / tempo;
    }
};

struct Silver : LookAndFeel_V4 {
    void drawButtonBackground(Graphics& g, Button& b, const Colour&, bool, bool down) override {
        auto r = b.getLocalBounds().toFloat().reduced(1.5f);
        g.setGradientFill(ColourGradient(Colour(down ? 0xffa8a8a8 : 0xfff2f2f2), 0, 0, Colour(0xffaeaeae), 0, r.getBottom(), false));
        g.fillRoundedRectangle(r, 5);
        g.setColour(Colour(b.getToggleState() ? 0xff1e88ff : 0xff6e6e6e));
        g.drawRoundedRectangle(r, 5, b.getToggleState() ? 3.0f : 1.0f);
    }
    void drawButtonText(Graphics& g, TextButton& b, bool, bool) override {
        g.setColour(Colour(0xff111111)); g.setFont(FontOptions(17.0f));
        g.drawFittedText(b.getButtonText(), b.getLocalBounds().reduced(3), Justification::centred, 2);
    }
    void drawLinearSlider(Graphics& g, int x, int y, int w, int h, float pos, float lo, float hi,
                          Slider::SliderStyle st, Slider& s) override {
        if (!s.isVertical()) { LookAndFeel_V4::drawLinearSlider(g, x, y, w, h, pos, lo, hi, st, s); return; }
        const float cx = x + w * 0.5f;
        g.setColour(Colours::black); g.fillRoundedRectangle(cx - 9, (float) y - 8, 18, h + 16.0f, 8);
        g.setGradientFill(ColourGradient(Colour(0xff777777), 0, pos - 14, Colour(0xff111111), 0, pos + 14, false));
        g.fillRoundedRectangle(cx - 22, pos - 13, 44, 26, 4);
        g.setColour(Colours::white); g.fillRect(cx - 20, pos - 1, 40.0f, 2.0f);
    }
};

struct Canvas : Component, private Timer {
    Engine& e; AudioDeviceManager& dm;
    Canvas(Engine& en, AudioDeviceManager& d) : e(en), dm(d) {
        setSize(1900, 912);
        page = false;
        btn("< STYLE CREATOR", { 8, 2, 170, 34 }, [this] { show(true); });
        btn("MIDI LEARN", { 1728, 2, 100, 34 }, [this] { soon(); });
        btn("NEXT >", { 1832, 2, 62, 34 }, [this] { show(true); });
        btn("STYLE", { 16, 50, 450, 32 }, [] {});
        const char* cats[] = { "Pop", "Dangdut", "Jazz", "Latin", "Rock", "Gamelan" };
        for (int i = 0; i < 6; ++i) btn(cats[i], { 16, 83 + i * 28, 170, 26 }, [this] { soon(); });
        const char* st[] = { "8 Beat", "16 Beat", "Ballad", "Pop Rock", "Dance Pop", "Soft Pop", "Funky Pop", "Disco",
            "8 Beat II", "16 Beat II", "Ballad II", "Pop Rock II", "Dance Pop II", "Soft Pop II", "Funky Pop II", "Disco II" };
        for (int i = 0; i < 16; ++i) btn(st[i], { 191 + (i % 4) * 69, 83 + (i / 4) * 70, 66, 67 }, [this, i] { if (i) soon(); });
        for (int i = 0; i < 3; ++i) fader({ 1590 + i * 115, 76, 56, 275 }, i == 0 ? 3 : i == 1 ? 0 : 4, i == 1 ? 0 : -26);
        auto* sp = slider({ 90, 395, 910, 28 }, false);
        sp->setRange(36, 84, 1); sp->setValue(e.split.load());
        sp->onValueChange = [this, sp] { e.split = (int) sp->getValue(); };
        acmp = btn("ACMP", { 16, 432, 52, 30 }, [this] { e.acmp = !e.acmp; });
        syncA = btn("SYNC START", { 72, 432, 100, 30 }, [this] { e.syncStart = !e.syncStart; });
        syncB = btn("SYNC STOP", { 176, 432, 100, 30 }, [this] { e.syncStop = !e.syncStop; });
        play = btn("PLAY", { 280, 432, 54, 30 }, [this] { e.start(); });
        btn("STOP", { 338, 432, 54, 30 }, [this] { e.stop(); });
        auto step = [this](int x, std::function<void(int)> f) {
            btn("-", { x, 432, 32, 30 }, [f] { f(-1); }); btn("+", { x + 36, 432, 32, 30 }, [f] { f(1); }); };
        step(466, [this](int v) { e.trans = jlimit(-12, 12, e.trans + v); });
        step(590, [this](int v) { e.oct = jlimit(-2, 2, e.oct + v); });
        step(760, [this](int v) { e.tempo = jlimit(40, 240, e.tempo + v); });
        btn("RESET TEMPO", { 836, 432, 110, 30 }, [this] { e.tempo = 110; });
        btn("PANIC", { 952, 432, 62, 30 }, [this] { e.panic(); });
        saveB = btn("SAVE", { 1852, 394, 46, 30 }, [this] { saving = !saving; });
        for (int i = 0; i < 16; ++i) btn(String(i + 1), { 1046 + i * 54, 426, 50, 32 }, [this, i] { bank(i); });
        btn("MIDI / AUDIO", { 1050, 466, 415, 32 }, [this] {
            DialogWindow::LaunchOptions o;
            auto* p = new AudioDeviceSelectorComponent(dm, 0, 0, 2, 2, true, false, true, false);
            p->setSize(520, 440);
            o.content.setOwned(p); o.dialogTitle = "Audio / MIDI"; o.launchAsync(); });
        btn("SOUNDFONT", { 1482, 466, 415, 32 }, [this] { choose("*.sf2", false, [this](File f) { loadFont(f); }); });
        sound = add(new ComboBox(), { 1300, 190, 220, 32 });
        const char* names[] = { "Grand Piano", "Electric Piano", "Organ", "Nylon Guitar", "Strings", "Brass", "Flute" };
        const int prog[] = { 0, 4, 16, 24, 48, 61, 73 };
        for (int i = 0; i < 7; ++i) sound->addItem(names[i], prog[i] + 1);
        sound->setSelectedId(1, dontSendNotification);
        sound->onChange = [this] { e.setSound(sound->getSelectedId() - 1); };
        for (int i = 0; i < 8; ++i) {
            const int x = 100 + i * 237, ch = i == 1 ? 1 : i == 2 ? 2 : i == 7 ? 9 : -1;
            btn("S", { x, 544, 24, 24 }, [this] { soon(); });
            auto* m = btn("M", { x + 30, 544, 24, 24 }, [] {});
            auto* f = fader({ x + 14, 580, 44, 58 }, ch, 0);
            m->onClick = [this, m, f, ch] {
                if (ch < 0) { soon(); return; }
                m->setToggleState(!m->getToggleState(), dontSendNotification);
                e.setVolume(ch, m->getToggleState() ? -26.0f : (float) f->getValue()); };
        }
        const char* parts[] = { "Intro 1", "Intro 2", "Intro 3", "Intro 4", "Intro 5", "Intro 6", "Intro 7", "Intro 8",
            "Var 1", "Var 2", "Var 3", "Var 4", "Var 5", "Var 6", "Var 7", "Var 8",
            "Fill 1", "Fill 2", "Fill 3", "Fill 4", "Break", "Ending 1", "Ending 2", "Ending 3", "Ending 4" };
        for (int i = 0; i < 25; ++i) {
            const int s = i == 0 ? Intro : i == 8 ? MainA : i == 9 ? MainB : i == 16 ? Fill : i == 21 ? Ending : -1;
            auto* b = btn(parts[i], { 10 + i * 76, 678, 74, 78 }, [this, s] {
                if (s < 0) soon(); else if (e.playing) e.pending = s; else e.section = s; });
            if (s >= 0) secBtn[s] = b;
        }
        page = true;
        btn("< MAIN", { 8, 2, 170, 34 }, [this] { show(false); });
        btn("Buka Style", { 16, 50, 180, 40 }, [this] { choose("*.pcstyle", false, [this](File f) {
            const auto t = f.loadFileAsString(); int i = 0;
            if (t.length() >= 96) for (auto& v : e.drum) for (auto& r : v) for (auto& b : r) b = t[i++] == '1';
            shown = -1; }); });
        btn("Simpan Style", { 204, 50, 180, 40 }, [this] { choose("*.pcstyle", true, [this](File f) {
            String t; for (auto& v : e.drum) for (auto& r : v) for (auto& b : r) t << (b ? '1' : '0');
            f.withFileExtension("pcstyle").replaceWithText(t); }); });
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
        addAndMakeVisible(keyboard);
        keyboard.setBounds(10, 778, 1886, 130);
        keyboard.setAvailableRange(36, 96);
        keyboard.setKeyWidth(1886 / 36.0f);
        keyboard.setKeyPressBaseOctave(5);
        if (file("PCArrangerSF2.txt").existsAsFile()) loadFont(File(file("PCArrangerSF2.txt").loadFileAsString()));
        show(false);
        startTimerHz(20);
    }

    void paint(Graphics& g) override {
        g.fillAll(Colour(0xffb9b9b9));
        g.setColour(Colour(0xff111111)); g.setFont(FontOptions(24.0f, Font::bold));
        g.drawText(creator ? "STYLE CREATOR" : "V A   A R R A N G E R", 650, 0, 600, 40, Justification::centred);
        g.setFont(FontOptions(17.0f));
        if (creator) {
            const char* rows[] = { "KICK", "SNARE", "HI-HAT" };
            for (int r = 0; r < 3; ++r) g.drawText(rows[r], 30, 180 + r * 170, 110, 40, Justification::left);
            for (int n = 0; n < 16; ++n) g.drawText(String(n + 1), 160 + n * 108, 130, 40, 30, Justification::centred);
            return;
        }
        const Rectangle<int> panels[] = { { 10, 44, 462, 320 }, { 1556, 44, 342, 320 }, { 10, 386, 1012, 124 },
                                          { 1040, 386, 858, 124 }, { 10, 524, 1888, 140 } };
        g.setColour(Colour(0xffa6a6a6));
        for (auto& r : panels) g.fillRoundedRectangle(r.toFloat(), 6);
        g.setGradientFill(ColourGradient(Colour(0xff3a1013), 0, 44, Colour(0xffd9675c), 0, 330, false));
        g.fillRect(490, 44, 1046, 282);
        g.setColour(Colour(0xff43201c)); g.fillRect(490, 326, 1046, 38);
        g.setColour(Colours::white);
        g.drawText(info, 500, 334, 1020, 24, Justification::left);
        g.drawRect(1294, 166, 232, 138, 2);
        g.drawText("RH 1", 1294, 240, 232, 30, Justification::centred);
        g.setColour(Colour(0xff111111));
        const char* f[] = { "LEFT", "RH 1", "RH 2" };
        for (int i = 0; i < 3; ++i) g.drawText(f[i], 1578 + i * 115, 46, 80, 24, Justification::centred);
        g.drawText("SPLIT " + MidiMessage::getMidiNoteName(e.split, true, true, 4), 14, 396, 76, 24, Justification::left);
        g.drawText("TRANS " + String(e.trans.load()), 396, 434, 70, 24, Justification::centred);
        g.drawText("OCT " + String(e.oct.load()), 524, 434, 62, 24, Justification::centred);
        g.drawText("TEMPO " + String(e.tempo.load()), 660, 434, 98, 24, Justification::centred);
        g.drawText("MIDI: " + String(MidiInput::getAvailableDevices().size()) + " input", 1500, 6, 220, 26, Justification::right);
        const char* mx[] = { "Rhythm", "Bass", "Chord 1", "Chord 2", "Pad", "Phrase 1", "Phrase 2", "Drums" };
        for (int i = 0; i < 8; ++i) g.drawText(mx[i], 67 + i * 237, 522, 120, 22, Justification::centred);
        g.setColour(Colour(0xff8a6d00)); g.drawText("BANK MEMORIES", 1300, 394, 340, 28, Justification::centred);
    }

private:
    MidiKeyboardComponent keyboard { e.keys, MidiKeyboardComponent::horizontalKeyboard };
    OwnedArray<Component> widgets; Array<Component*> pageA, pageB;
    TextButton *acmp, *syncA, *syncB, *play, *saveB, *secBtn[5] {};
    ToggleButton* grid[3][16];
    ComboBox* sound;
    std::unique_ptr<FileChooser> chooser;
    String message, info;
    bool page = false, creator = false, saving = false;
    int shown = -1;

    template <class T> T* add(T* c, Rectangle<int> r) {
        widgets.add(c); (page ? pageB : pageA).add(c); addAndMakeVisible(c); c->setBounds(r); return c;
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
        creator = c;
        for (auto* w : pageA) w->setVisible(!c);
        for (auto* w : pageB) w->setVisible(c);
        repaint();
    }
    void soon() { message = "Fitur ini belum tersedia"; }
    static File file(const String& n) { return File::getSpecialLocation(File::userApplicationDataDirectory).getChildFile(n); }
    void loadFont(const File& f) {
        const bool ok = e.load(f);
        if (ok) { file("PCArrangerSF2.txt").replaceWithText(f.getFullPathName()); e.setSound(sound->getSelectedId() - 1); }
        message = ok ? "SoundFont: " + f.getFileName() : String("Gagal memuat SoundFont");
    }
    void bank(int i) {
        StringArray lines; lines.addLines(file("VAbanks.txt").loadFileAsString());
        while (lines.size() < 16) lines.add({});
        if (saving) {
            lines.set(i, String(sound->getSelectedId()) + " " + String(e.tempo.load()) + " " + String(e.split.load())
                         + " " + String(e.trans.load()) + " " + String(e.oct.load()));
            file("VAbanks.txt").replaceWithText(lines.joinIntoString("\n"));
            saving = false; message = "Tersimpan di bank " + String(i + 1);
            return;
        }
        auto v = StringArray::fromTokens(lines[i], false);
        if (v.size() < 5) { message = "Bank kosong"; return; }
        sound->setSelectedId(v[0].getIntValue());
        e.tempo = v[1].getIntValue(); e.split = v[2].getIntValue(); e.trans = v[3].getIntValue(); e.oct = v[4].getIntValue();
    }
    void choose(const String& pattern, bool save, std::function<void(File)> done) {
        chooser = std::make_unique<FileChooser>("Pilih file", File(), pattern);
        const int flags = FileBrowserComponent::canSelectFiles
            | (save ? FileBrowserComponent::saveMode | FileBrowserComponent::warnAboutOverwriting : FileBrowserComponent::openMode);
        chooser->launchAsync(flags, [done](const FileChooser& c) { if (c.getResult() != File()) done(c.getResult()); });
    }
    void timerCallback() override {
        const char* types[] = { "", "m", "7", "m7", "maj7" };
        const char* roots[] = { "C", "C#", "D", "Eb", "E", "F", "F#", "G", "Ab", "A", "Bb", "B" };
        info = String(e.playing ? "PLAY" : "STOP") + "  |  " + sectionNames[e.section] + "  |  " + roots[e.root] + types[e.type] + "  |  " + message;
        acmp->setToggleState(e.acmp, dontSendNotification);
        syncA->setToggleState(e.syncStart && !e.playing, dontSendNotification);
        syncB->setToggleState(e.syncStop, dontSendNotification);
        play->setToggleState(e.playing, dontSendNotification);
        saveB->setToggleState(saving, dontSendNotification);
        for (int i = 0; i < 5; ++i) secBtn[i]->setToggleState(e.section == i, dontSendNotification);
        const int v = e.section == MainB ? 1 : 0;
        if (v != shown) {
            shown = v;
            for (int r = 0; r < 3; ++r)
                for (int n = 0; n < 16; ++n) grid[r][n]->setToggleState(e.drum[v][r][n], dontSendNotification);
        }
        repaint();
    }
};

class Main : public Component {
public:
    Main() {
        setLookAndFeel(&look);
        dm.initialiseWithDefaultDevices(0, 2);
        for (auto& d : MidiInput::getAvailableDevices()) dm.setMidiInputDeviceEnabled(d.identifier, true);
        dm.addMidiInputDeviceCallback({}, &e.collector);
        dm.addAudioCallback(&e);
        canvas = std::make_unique<Canvas>(e, dm);
        addAndMakeVisible(*canvas);
        setSize(1240, 595);
    }
    ~Main() override {
        dm.removeAudioCallback(&e); dm.removeMidiInputDeviceCallback({}, &e.collector);
        canvas.reset(); setLookAndFeel(nullptr);
    }
    void resized() override { canvas->setTransform(AffineTransform::scale(getWidth() / 1900.0f, getHeight() / 912.0f)); }
private:
    Silver look;
    Engine e;
    AudioDeviceManager dm;
    std::unique_ptr<Canvas> canvas;
};

struct Window : DocumentWindow {
    Window() : DocumentWindow("VA Arranger 0.9", Colours::black, allButtons) {
        setUsingNativeTitleBar(true);
        setContentOwned(new Main(), true);
        setResizable(true, false);
        centreWithSize(getWidth(), getHeight());
        setVisible(true);
    }
    void closeButtonPressed() override { JUCEApplication::getInstance()->systemRequestedQuit(); }
};
struct App : JUCEApplication {
    std::unique_ptr<Window> w;
    const String getApplicationName() override { return "PC Arranger Studio"; }
    const String getApplicationVersion() override { return "0.8.0"; }
    void initialise(const String&) override { w = std::make_unique<Window>(); }
    void shutdown() override { w.reset(); }
};
START_JUCE_APPLICATION(App)
