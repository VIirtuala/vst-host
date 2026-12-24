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

    std::unique_ptr<AudioPluginInstance> vst;
    MidiBuffer vmidi; AudioBuffer<float> vbuf; int block = 512;
    void setVst(std::unique_ptr<AudioPluginInstance> p) {
        if (p) p->prepareToPlay(rate, block);
        { const ScopedLock l(lock); std::swap(vst, p); vmidi.clear(); }
    }
    StringArray presets() { const ScopedLock l(lock); StringArray a; if (font) for (int i = 0; i < tsf_get_presetcount(font); ++i) a.add(tsf_get_presetname(font, i)); return a; }
    void setPreset(int ch, int index) { const ScopedLock l(lock); if (font && index >= 0) tsf_channel_set_presetindex(font, ch, index); }
    Engine() { resetPattern(); std::fill(sent, sent + 128, -1); }
    void setVolume(int ch, float db) {
        const ScopedLock l(lock);
        vol[ch] = db <= -26.0f ? 0.0f : Decibels::decibelsToGain(db);
        if (font) tsf_channel_set_volume(font, ch, vol[ch]);
    }
    void panic() {
        stop();
        const ScopedLock l(lock);
        if (vst) vst->reset();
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
    void start() { const ScopedLock l(lock); step = 0; wait = 0; playing = true; }
    void stop()  { const ScopedLock l(lock); playing = false; pending = -1; release(); if (section == Intro || section == Ending || section == Fill) section = MainA; }

    void audioDeviceAboutToStart(AudioIODevice* d) override {
        const ScopedLock l(lock);
        rate = d->getCurrentSampleRate();
        collector.reset(rate);
        tmp.resize(16384);
        block = d->getCurrentBufferSizeSamples();
        if (vst) vst->prepareToPlay(rate, block);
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
        if (chans < 1) return;
        for (int done = 0; done < n;) {
            if (playing && wait <= 0) tick();
            int len = jmin(n - done, 4096);
            if (playing) len = jmin(len, jmax(1, (int) std::ceil(wait)));
            if (font) {
                tsf_render_float(font, tmp.data(), len, 0);
                FloatVectorOperations::copy(out[0] + done, tmp.data(), len);
                if (chans > 1) FloatVectorOperations::copy(out[1] + done, tmp.data() + len, len);
            }
            if (playing) wait -= len;
            done += len;
        }
        if (vst) {
            vbuf.setSize(jmax(2, vst->getTotalNumInputChannels(), vst->getTotalNumOutputChannels()), n, false, false, true);
            vbuf.clear();
            vst->processBlock(vbuf, vmidi);
            for (int c = 0; c < jmin(2, chans); ++c) FloatVectorOperations::addWithMultiply(out[c], vbuf.getReadPointer(c), vol[0], n);
        }
        vmidi.clear();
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
                note(acmp || vol[3] > 0 ? 3 : 0, k, m.getFloatVelocity());
                if (acmp) { held.addIfNotAlreadyThere(k); detect(); }
            } else {
                sent[k] = jlimit(0, 127, k + trans + 12 * oct);
                if (vst) vmidi.addEvent(MidiMessage::noteOn(1, sent[k], m.getFloatVelocity()), 0);
                else note(0, sent[k], m.getFloatVelocity());
                note(4, sent[k], m.getFloatVelocity());
            }
        } else if (m.isNoteOff()) {
            if (sent[k] >= 0) { vmidi.addEvent(MidiMessage::noteOff(1, sent[k]), 0); off(0, sent[k]); off(4, sent[k]); sent[k] = -1; }
            else { off(0, k); off(3, k); }
            if (held.contains(k)) {
                held.removeFirstMatchingValue(k);
                if (held.isEmpty() && syncStop && playing) { stop(); syncStart = true; }
            }
        } else if (vmidi.addEvent(m, 0); font && m.isController()) tsf_channel_midi_control(font, 0, m.getControllerNumber(), m.getControllerValue());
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

struct SplitKeys : MidiKeyboardComponent {
    Engine& e;
    SplitKeys(Engine& en) : MidiKeyboardComponent(en.keys, horizontalKeyboard), e(en) {}
    void red(int n, Graphics& g, Rectangle<float> a) {
        if (!e.acmp || n >= e.split) return;
        g.setColour(Colours::red.withAlpha(0.45f)); g.fillRect(a.reduced(1));
        if (n == e.split - 1) { g.setColour(Colours::red); g.fillRect(a.removeFromRight(4)); }
    }
    void drawWhiteNote(int n, Graphics& g, Rectangle<float> a, bool d, bool o, Colour l, Colour t) override {
        MidiKeyboardComponent::drawWhiteNote(n, g, a, d, o, l, t); red(n, g, a); }
    void drawBlackNote(int n, Graphics& g, Rectangle<float> a, bool d, bool o, Colour f) override {
        MidiKeyboardComponent::drawBlackNote(n, g, a, d, o, f); red(n, g, a); }
};

struct Chip : TextButton {
    std::function<void(juce::Point<int>)> dropped;
    void mouseUp(const MouseEvent& ev) override { TextButton::mouseUp(ev); if (ev.mouseWasDraggedSinceMouseDown() && dropped) dropped(ev.getScreenPosition()); }
};

struct PluginWindow : DocumentWindow {
    TextButton save { "SAVE - lalu seret ke Bank Memories" };
    struct Body : Component {
        std::unique_ptr<AudioProcessorEditor> ed; TextButton& b;
        Body(AudioProcessorEditor* a, TextButton& t) : ed(a), b(t) { addAndMakeVisible(*ed); addAndMakeVisible(b); fit(); }
        void fit() { setSize(jmax(320, ed->getWidth()), ed->getHeight() + 36); b.setBounds(0, 0, getWidth(), 34); ed->setTopLeftPosition(0, 36); }
        void childBoundsChanged(Component* c) override { if (c == ed.get()) fit(); }
    };
    PluginWindow(AudioPluginInstance& p) : DocumentWindow(p.getName(), Colours::darkgrey, closeButton) {
        setUsingNativeTitleBar(true);
        AudioProcessorEditor* ed = p.hasEditor() ? p.createEditorIfNeeded() : nullptr;
        if (ed == nullptr) ed = new GenericAudioProcessorEditor(p);
        setContentOwned(new Body(ed, save), true);
        centreWithSize(getWidth(), getHeight()); setVisible(true);
    }
    void closeButtonPressed() override { setVisible(false); }
};

struct Canvas : Component, private Timer {
    Engine& e; AudioDeviceManager& dm;
    Canvas(Engine& en, AudioDeviceManager& d) : e(en), dm(d) {
        setSize(1900, 912);
        page = false;
        btn("FILE", { 8, 2, 90, 34 }, [this] { fileMenu(); });
        btn("MIDI LEARN", { 1728, 2, 100, 34 }, [this] { soon(); });
        btn("STYLE", { 16, 50, 450, 32 }, [] {});
        const char* cats[] = { "Pop", "Dangdut", "Jazz", "Latin", "Rock", "Gamelan" };
        for (int i = 0; i < 6; ++i) btn(cats[i], { 16, 83 + i * 28, 170, 26 }, [this] { soon(); });
        const char* st[] = { "8 Beat", "16 Beat", "Ballad", "Pop Rock", "Dance Pop", "Soft Pop", "Funky Pop", "Disco",
            "8 Beat II", "16 Beat II", "Ballad II", "Pop Rock II", "Dance Pop II", "Soft Pop II", "Funky Pop II", "Disco II" };
        for (int i = 0; i < 16; ++i) {
            const String name(st[i]);
            btn(name, { 191 + (i % 4) * 69, 83 + (i / 4) * 70, 66, 46 }, [this, name] { useStyle(name); });
            btn("Edit", { 191 + (i % 4) * 69, 130 + (i / 4) * 70, 66, 20 }, [this, name] { useStyle(name); show(true); });
        }
        for (int i = 0; i < 3; ++i) faders[i] = fader({ 1590 + i * 115, 90, 56, 260 }, i == 0 ? 3 : i == 1 ? 0 : 4, i == 1 ? 0 : -26);
        const char* parts3[] = { "LEFT", "RH 1", "RH 2" };
        for (int i = 0; i < 3; ++i) partB[i] = btn(parts3[i], { 1564 + i * 111, 46, 108, 32 }, [this, i] { pickInstrument(i); });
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
        btn("MIDI / AUDIO", { 102, 2, 170, 34 }, [this] {
            DialogWindow::LaunchOptions o;
            auto* p = new AudioDeviceSelectorComponent(dm, 0, 0, 2, 2, true, false, true, false);
            p->setSize(520, 440);
            o.content.setOwned(p); o.dialogTitle = "Audio / MIDI"; o.launchAsync(); });
        btn("VST", { 1482, 466, 300, 32 }, [this] { vstMenu(); });
        btn("EDIT VST", { 1786, 466, 111, 32 }, [this] { editVst(); });
        chip = add(new Chip(), { 1050, 466, 415, 32 });
        chip->setButtonText("Belum ada VST");
        chip->dropped = [this](juce::Point<int> screen) {
            const auto p = getLocalPoint(nullptr, screen);
            for (int i = 0; i < 16; ++i) if (Rectangle<int>(1046 + i * 54, 426, 50, 32).contains(p)) store(i);
        };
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
        btn("Simpan Style", { 204, 50, 180, 40 }, [this] {
            if (styleName.isNotEmpty()) savePattern(styleFile(styleName));
            else choose("*.pcstyle", true, [this](File f) { savePattern(f.withFileExtension("pcstyle")); }); });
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
        g.setColour(Colour(0xff111111));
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
    SplitKeys keyboard { e };
    Slider* faders[3] {}; TextButton* partB[3] {}; Chip* chip = nullptr;
    int inst[3] { -1, -1, -1 };
    String styleName, vstPath;
    VST3PluginFormat vst3;
    std::unique_ptr<PluginWindow> editor;
    MemoryBlock snapshot;
    OwnedArray<Component> widgets; Array<Component*> pageA, pageB;
    TextButton *acmp, *syncA, *syncB, *play, *saveB, *secBtn[5] {};
    ToggleButton* grid[3][16];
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
        if (ok) { file("PCArrangerSF2.txt").replaceWithText(f.getFullPathName()); for (int p = 0; p < 3; ++p) setInstrument(p, inst[p]); }
        message = ok ? "SoundFont: " + f.getFileName() : String("Gagal memuat SoundFont");
    }
    static File styleFile(const String& n) { auto d = file("PCArrangerStyles"); d.createDirectory(); return d.getChildFile(n + ".pcstyle"); }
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
        m.addItem("Open Style...", [this] { choose("*.pcstyle", false, [this](File f) { styleName.clear(); loadPattern(f); }); });
        m.addItem("Load SoundFont...", [this] { choose("*.sf2", false, [this](File f) { loadFont(f); }); });
        m.showMenuAsync({});
    }
    void setInstrument(int part, int index) {
        const int ch[] = { 3, 0, 4 };
        inst[part] = index; e.setPreset(ch[part], index);
        const auto names = e.presets();
        const char* label[] = { "LEFT", "RH 1", "RH 2" };
        partB[part]->setButtonText(String(label[part]) + (isPositiveAndBelow(index, names.size()) ? "\n" + names[index] : String()));
    }
    void pickInstrument(int part) {
        const auto names = e.presets();
        if (names.isEmpty()) { message = "Muat SoundFont dulu: FILE > Load SoundFont"; return; }
        PopupMenu m;
        for (int a = 0; a < names.size(); a += 16) {
            PopupMenu g;
            for (int i = a; i < jmin(a + 16, names.size()); ++i)
                g.addItem(names[i], true, i == inst[part], [this, part, i] {
                    setInstrument(part, i); if (faders[part]->getValue() <= -26) faders[part]->setValue(0); });
            m.addSubMenu(String(a + 1) + " - " + names[a], g);
        }
        m.showMenuAsync(PopupMenu::Options().withTargetComponent(partB[part]));
    }
    bool loadVst(const String& path) {
        OwnedArray<PluginDescription> found; vst3.findAllTypesForFile(found, path);
        AudioPluginFormatManager fm; fm.addFormat(new VST3PluginFormat());
        String error = "bukan VST3 yang valid";
        for (auto* d : found) if (d->isInstrument) {
            if (auto p = fm.createPluginInstance(*d, 44100, e.block, error)) {
                editor.reset(); snapshot.reset(); vstPath = path;
                chip->setButtonText(":: " + p->getName() + " (seret ke bank)");
                message = "VST aktif: " + p->getName();
                e.setVst(std::move(p)); return true;
            }
        }
        message = "Gagal memuat VST: " + error; return false;
    }
    void removeVst() { editor.reset(); e.setVst(nullptr); vstPath.clear(); snapshot.reset(); chip->setButtonText("Belum ada VST"); }
    void vstMenu() {
        PopupMenu m;
        m.addItem("Tanpa VST (pakai SoundFont)", [this] { removeVst(); });
        m.addSeparator();
        for (auto& path : vst3.searchPathsForPlugins(vst3.getDefaultLocationsToSearch(), true, false))
            m.addItem(File(path).getFileNameWithoutExtension(), [this, path] { loadVst(path); });
        m.showMenuAsync(PopupMenu::Options().withMaximumNumColumns(4));
    }
    void editVst() {
        if (!e.vst) { message = "Pilih VST dulu"; return; }
        if (!editor) {
            editor = std::make_unique<PluginWindow>(*e.vst);
            editor->save.onClick = [this] { snapshot.reset(); e.vst->getStateInformation(snapshot); message = "Tersimpan. Seret nama VST ke nomor bank"; };
        }
        editor->setVisible(true); editor->toFront(true);
    }
    void store(int i) {
        MemoryBlock state = snapshot;
        if (e.vst && state.isEmpty()) e.vst->getStateInformation(state);
        StringArray v { String(inst[0]), String(inst[1]), String(inst[2]), String(e.tempo.load()), String(e.split.load()),
                        String(e.trans.load()), String(e.oct.load()), vstPath, state.toBase64Encoding() };
        file("PCABank" + String(i + 1) + ".txt").replaceWithText(v.joinIntoString("\n"));
        saving = false; message = "Tersimpan di bank " + String(i + 1);
    }
    void bank(int i) {
        if (saving) { store(i); return; }
        StringArray v; v.addLines(file("PCABank" + String(i + 1) + ".txt").loadFileAsString());
        if (v.size() < 7) { message = "Bank kosong"; return; }
        for (int p = 0; p < 3; ++p) setInstrument(p, v[p].getIntValue());
        e.tempo = v[3].getIntValue(); e.split = v[4].getIntValue(); e.trans = v[5].getIntValue(); e.oct = v[6].getIntValue();
        if (v[7].isEmpty()) removeVst();
        else if (v[7] == vstPath || loadVst(v[7])) {
            MemoryBlock state;
            if (state.fromBase64Encoding(v[8])) e.vst->setStateInformation(state.getData(), (int) state.getSize());
            snapshot = state;
        }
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
        keyboard.repaint();
        repaint();
    }
};

class Main : public Component {
public:
    Main() {
        setLookAndFeel(&look);
        auto xml = parseXML(settings());
        dm.initialise(0, 2, xml.get(), true);
        for (auto& d : MidiInput::getAvailableDevices()) dm.setMidiInputDeviceEnabled(d.identifier, true);
        dm.addMidiInputDeviceCallback({}, &e.collector);
        dm.addAudioCallback(&e);
        canvas = std::make_unique<Canvas>(e, dm);
        addAndMakeVisible(*canvas);
        setSize(1240, 595);
    }
    ~Main() override {
        if (auto xml = dm.createStateXml()) xml->writeTo(settings());
        dm.removeAudioCallback(&e); dm.removeMidiInputDeviceCallback({}, &e.collector);
        canvas.reset(); setLookAndFeel(nullptr);
    }
    void resized() override { canvas->setTransform(AffineTransform::scale(getWidth() / 1900.0f, getHeight() / 912.0f)); }
private:
    static File settings() { return File::getSpecialLocation(File::userApplicationDataDirectory).getChildFile("PCAAudio.xml"); }
    Silver look;
    Engine e;
    AudioDeviceManager dm;
    std::unique_ptr<Canvas> canvas;
};

struct Window : DocumentWindow {
    Window() : DocumentWindow("PC Arranger Studio 0.9", Colours::black, allButtons) {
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
