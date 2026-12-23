#include <juce_audio_utils/juce_audio_utils.h>
#define TSF_IMPLEMENTATION
#include <tsf.h>
using namespace juce;

enum Section { Intro, MainA, MainB, Fill, Ending };
static const char* sectionNames[] = { "INTRO", "MAIN A", "MAIN B", "FILL", "ENDING" };
static const int split = 60;                       // chord zone: below C4
static const int drumNotes[] = { 36, 38, 42 };     // kick, snare, hi-hat

class Engine : public AudioIODeviceCallback {
public:
    MidiMessageCollector collector;
    MidiKeyboardState keys;
    std::atomic<bool> playing { false }, acmp { true }, syncStart { true }, syncStop { false };
    std::atomic<int> section { MainA }, pending { -1 }, root { 0 }, type { 0 }, tempo { 110 };
    std::atomic<bool> drum[2][3][16] {};

    Engine() {
        for (int v = 0; v < 2; ++v)
            for (int s = 0; s < 16; ++s) {
                drum[v][0][s] = s % 8 == 0 || (v == 1 && s == 10);
                drum[v][1][s] = s % 8 == 4;
                drum[v][2][s] = v == 1 || s % 2 == 0;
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
        tsf* old;
        { const ScopedLock l(lock); old = font; font = f; }
        if (old) tsf_close(old);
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
    int step = 0, bass = -1;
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
            if (acmp && k < split) { held.addIfNotAlreadyThere(k); detect(); }
            else note(0, k, m.getFloatVelocity());
        } else if (m.isNoteOff()) {
            off(0, k);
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
            bass = 36 + root + (step % 8 == 0 ? 0 : 7);
            note(1, bass, 0.85f);
            for (int i : { 0, third, 7, type == 4 ? 11 : (type >= 2 ? 10 : 12) }) {
                chordOn.add(55 + (root + i + 5) % 12);
                note(2, chordOn.getLast(), 0.5f);
            }
        }
        ++step;
        wait += rate * 15.0 / tempo;
    }
};

class Main : public Component, private Timer {
public:
    Main() {
        for (auto* c : std::initializer_list<Component*> { &loadBtn, &audioBtn, &playBtn, &acmpBtn, &syncA, &syncB,
                 &saveBtn, &openBtn, &sound, &tempo, &status, &keyboard }) addAndMakeVisible(c);
        for (int i = 0; i < 5; ++i) {
            sec[i].setButtonText(sectionNames[i]); addAndMakeVisible(sec[i]);
            sec[i].onClick = [this, i] { if (e.playing) e.pending = i; else e.section = i; };
        }
        for (int r = 0; r < 3; ++r)
            for (int s = 0; s < 16; ++s) {
                addAndMakeVisible(grid[r][s]);
                grid[r][s].onClick = [this, r, s] { e.drum[shown][r][s] = grid[r][s].getToggleState(); };
            }
        acmpBtn.setClickingTogglesState(false);
        acmpBtn.onClick = [this] { e.acmp = !e.acmp; };
        syncA.onClick = [this] { e.syncStart = !e.syncStart; };
        syncB.onClick = [this] { e.syncStop = !e.syncStop; };
        playBtn.onClick = [this] { if (e.playing) e.stop(); else e.start(); };
        tempo.setRange(40, 240, 1); tempo.setValue(110); tempo.setTextValueSuffix(" BPM");
        tempo.onValueChange = [this] { e.tempo = (int) tempo.getValue(); };
        const StringArray names { "Grand Piano", "Electric Piano", "Organ", "Nylon Guitar", "Strings", "Brass", "Flute" };
        const int programs[] = { 0, 4, 16, 24, 48, 61, 73 };
        for (int i = 0; i < names.size(); ++i) sound.addItem(names[i], programs[i] + 1);
        sound.setSelectedId(1);
        sound.onChange = [this] { e.setSound(sound.getSelectedId() - 1); };
        loadBtn.onClick = [this] { choose("*.sf2", false, [this](File f) { loadFont(f); }); };
        saveBtn.onClick = [this] { choose("*.pcstyle", true, [this](File f) {
            String s;
            for (auto& v : e.drum) for (auto& r : v) for (auto& b : r) s << (b ? '1' : '0');
            f.withFileExtension("pcstyle").replaceWithText(s); }); };
        openBtn.onClick = [this] { choose("*.pcstyle", false, [this](File f) {
            const auto s = f.loadFileAsString();
            if (s.length() < 96) return;
            int i = 0;
            for (auto& v : e.drum) for (auto& r : v) for (auto& b : r) b = s[i++] == '1';
            shown = -1; }); };
        audioBtn.onClick = [this] {
            DialogWindow::LaunchOptions o;
            auto* p = new AudioDeviceSelectorComponent(dm, 0, 0, 2, 2, true, false, true, false);
            p->setSize(520, 440);
            o.content.setOwned(p); o.dialogTitle = "Audio / MIDI"; o.launchAsync(); };

        dm.initialiseWithDefaultDevices(0, 2);
        for (auto& d : MidiInput::getAvailableDevices()) dm.setMidiInputDeviceEnabled(d.identifier, true);
        dm.addMidiInputDeviceCallback({}, &e.collector);
        dm.addAudioCallback(&e);
        keyboard.setAvailableRange(36, 96);
        keyboard.setKeyPressBaseOctave(5);
        status.setText("Muat SoundFont (.sf2) dulu agar berbunyi", dontSendNotification);
        if (saved().existsAsFile()) loadFont(File(saved().loadFileAsString()));
        setSize(1100, 600);
        startTimerHz(20);
    }
    ~Main() override { dm.removeAudioCallback(&e); dm.removeMidiInputDeviceCallback({}, &e.collector); }

    void paint(Graphics& g) override { g.fillAll(Colour(0xff1b1e24)); }
    void resized() override {
        auto a = getLocalBounds().reduced(10);
        auto row = [&a](int h, std::initializer_list<Component*> items) {
            auto r = a.removeFromTop(h);
            const int w = r.getWidth() / (int) items.size();
            for (auto* c : items) c->setBounds(r.removeFromLeft(w).reduced(3));
        };
        row(40, { &loadBtn, &audioBtn, &sound, &openBtn, &saveBtn });
        row(40, { &status });
        row(40, { &tempo });
        row(48, { &playBtn, &acmpBtn, &syncA, &syncB });
        row(48, { &sec[0], &sec[1], &sec[2], &sec[3], &sec[4] });
        keyboard.setBounds(a.removeFromBottom(150));
        keyboard.setKeyWidth(keyboard.getWidth() / 36.0f);
        for (int r = 0; r < 3; ++r) {
            auto line = a.removeFromTop(a.getHeight() / (3 - r));
            const int w = line.getWidth() / 16;
            for (int s = 0; s < 16; ++s) grid[r][s].setBounds(line.removeFromLeft(w));
        }
    }

private:
    Engine e;
    AudioDeviceManager dm;
    MidiKeyboardComponent keyboard { e.keys, MidiKeyboardComponent::horizontalKeyboard };
    TextButton loadBtn { "Muat SoundFont" }, audioBtn { "Audio / MIDI" }, playBtn { "START" }, acmpBtn { "ACMP" },
        syncA { "SYNC START" }, syncB { "SYNC STOP" }, saveBtn { "Simpan Style" }, openBtn { "Buka Style" }, sec[5];
    ToggleButton grid[3][16];
    ComboBox sound;
    Slider tempo;
    Label status;
    std::unique_ptr<FileChooser> chooser;
    int shown = -1;

    static File saved() { return File::getSpecialLocation(File::userApplicationDataDirectory).getChildFile("PCArrangerSF2.txt"); }
    void loadFont(const File& f) {
        const bool ok = e.load(f);
        if (ok) { saved().replaceWithText(f.getFullPathName()); e.setSound(sound.getSelectedId() - 1); }
        status.setText(ok ? "SoundFont: " + f.getFileName() : String("Gagal memuat SoundFont"), dontSendNotification);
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
        playBtn.setButtonText(e.playing ? "STOP" : "START");
        acmpBtn.setToggleState(e.acmp, dontSendNotification);
        syncA.setToggleState(e.syncStart && !e.playing, dontSendNotification);
        syncB.setToggleState(e.syncStop, dontSendNotification);
        for (int i = 0; i < 5; ++i) sec[i].setToggleState(e.section == i, dontSendNotification);
        playBtn.setTooltip(String(roots[e.root]) + types[e.type]);
        acmpBtn.setButtonText("ACMP  " + String(roots[e.root]) + types[e.type]);
        const int v = e.section == MainB ? 1 : 0;
        if (v != shown) {
            shown = v;
            for (int r = 0; r < 3; ++r)
                for (int s = 0; s < 16; ++s) grid[r][s].setToggleState(e.drum[v][r][s], dontSendNotification);
        }
    }
};

struct Window : DocumentWindow {
    Window() : DocumentWindow("PC Arranger Studio 0.8", Colours::black, allButtons) {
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
