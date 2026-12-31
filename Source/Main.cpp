// V Instrument - bank memori instrumen (SF2 / VST3) bergaya stage keyboard
#include <juce_audio_utils/juce_audio_utils.h>
#define TSF_IMPLEMENTATION
#include <tsf.h>
using namespace juce;

constexpr int NP = 16, tFader = 0, tSlot = 1, NT = tSlot + NP;

static Image makeIcon(int s) {
    Image im(Image::ARGB, s, s, true); Graphics g(im);
    g.setColour(Colour(0xffc4122f)); g.fillRoundedRectangle(0, 0, (float) s, (float) s, s * 0.18f);
    g.setColour(Colours::white); g.setFont(Font(s * 0.82f, Font::bold));
    g.drawText("V", 0, 0, s, s, Justification::centred);
    return im;
}

struct Popup : DocumentWindow {
    Popup(const String& t, Component* c) : DocumentWindow(t, Colour(0xff2b3138), DocumentWindow::closeButton) {
        setUsingNativeTitleBar(true); setContentOwned(c, true); centreWithSize(getWidth(), getHeight()); setVisible(true);
    }
    void closeButtonPressed() override { setVisible(false); }
};

static const uint32 padDefault = 0xff2b3138;

struct ColourPanel : Component, ChangeListener {
    Colour& target; std::function<void()> changed;
    TextButton reset { "RESET WARNA PAD" };
    ColourSelector sel { ColourSelector::showColourAtTop | ColourSelector::showSliders | ColourSelector::showColourspace };
    ColourPanel(Colour& c, std::function<void()> f) : target(c), changed(f) {
        sel.setCurrentColour(target, dontSendNotification); sel.addChangeListener(this);
        reset.onClick = [this] { sel.setCurrentColour(Colour(padDefault)); };
        addAndMakeVisible(sel); addAndMakeVisible(reset); setSize(340, 390);
    }
    void changeListenerCallback(ChangeBroadcaster*) override { target = sel.getCurrentColour(); changed(); }
    void resized() override { sel.setBounds(10, 10, 320, 332); reset.setBounds(10, 350, 320, 30); }
};

static const char* fxNames[] = { "Delay waktu (dtk)", "Delay feedback", "Delay mix", "Reverb ruang", "Reverb mix" };
static const float fxDefaults[] = { 0.35f, 0.35f, 0.0f, 0.5f, 0.0f };

struct FxPanel : Component {
    Slider k[5]; Label l[5];
    FxPanel(std::atomic<float>* v) {
        for (int i = 0; i < 5; ++i) {
            k[i].setRange(i == 0 ? 0.05 : 0.0, i == 1 ? 0.9 : 1.0, 0.01);
            k[i].setValue(v[i].load(), dontSendNotification);
            k[i].onValueChange = [this, v, i] { v[i] = (float) k[i].getValue(); };
            l[i].setText(fxNames[i], dontSendNotification);
            addAndMakeVisible(k[i]); addAndMakeVisible(l[i]);
        }
        setSize(460, 220);
    }
    void resized() override { for (int i = 0; i < 5; ++i) { l[i].setBounds(10, 10 + i * 40, 130, 30); k[i].setBounds(140, 10 + i * 40, 310, 30); } }
};

// Modul: 0 instrumen, 1 delay, 2 reverb, 3 output. cable[sumber][tujuan - 1]
struct WiringPanel : Component {
    std::atomic<bool> (&cable)[3][3]; int from = -1; Point<int> mouse;
    WiringPanel(std::atomic<bool> (&c)[3][3]) : cable(c) { setSize(660, 240); }
    Rectangle<int> box(int i) const { return { 20 + i * 170, i == 1 ? 40 : i == 2 ? 140 : 90, 110, 60 }; }
    Point<int> outPort(int i) const { return { box(i).getRight(), box(i).getCentreY() }; }
    Point<int> inPort(int i) const { return { box(i).getX(), box(i).getCentreY() }; }
    void wire(Graphics& g, Point<int> a, Point<int> b) {
        Path p; p.startNewSubPath(a.toFloat());
        p.cubicTo(a.x + 60.0f, (float) a.y, b.x - 60.0f, (float) b.y, (float) b.x, (float) b.y);
        g.setColour(Colours::orange); g.strokePath(p, PathStrokeType(3.0f));
    }
    void paint(Graphics& g) override {
        g.fillAll(Colour(0xff14181c));
        const char* n[] = { "INSTRUMEN", "DELAY", "REVERB", "OUTPUT" };
        for (int i = 0; i < 4; ++i) {
            g.setColour(Colour(0xff39424c)); g.fillRoundedRectangle(box(i).toFloat(), 6);
            g.setColour(Colours::white); g.drawText(n[i], box(i), Justification::centred);
            g.setColour(Colours::lime);
            if (i < 3) g.fillEllipse(Rectangle<int>(14, 14).withCentre(outPort(i)).toFloat());
            if (i > 0) g.fillEllipse(Rectangle<int>(14, 14).withCentre(inPort(i)).toFloat());
        }
        for (int a = 0; a < 3; ++a) for (int b = 0; b < 3; ++b) if (cable[a][b]) wire(g, outPort(a), inPort(b + 1));
        if (from >= 0) wire(g, outPort(from), mouse);
        g.setColour(Colours::grey);
        g.drawText("Tarik dari titik kanan ke titik kiri. Tarik ulang jalur yang sama untuk mencabut.", 10, 212, 640, 20, Justification::centred);
    }
    void mouseDown(const MouseEvent& e) override {
        from = -1; mouse = e.getPosition();
        for (int i = 0; i < 3; ++i) if (outPort(i).getDistanceFrom(mouse) < 14) from = i;
    }
    void mouseDrag(const MouseEvent& e) override { mouse = e.getPosition(); repaint(); }
    void mouseUp(const MouseEvent& e) override {
        for (int d = 1; d < 4; ++d)
            if (from >= 0 && d != from && inPort(d).getDistanceFrom(e.getPosition()) < 20) {
                const bool on = !cable[from][d - 1];
                cable[from][d - 1] = on;
                if (on && from == 1 && d == 2) cable[2][0] = false;   // cegah loop
                if (on && from == 2 && d == 1) cable[1][1] = false;
            }
        from = -1; repaint();
    }
};

struct Slot {
    String path;
    std::unique_ptr<AudioPluginInstance> vst;
    std::unique_ptr<Popup> editor;     // dihapus sebelum vst
    tsf* sf = nullptr;
    ~Slot() { if (sf) tsf_close(sf); }
    bool loaded() const { return sf != nullptr || vst != nullptr; }
};

// Roda pitch/mod dan fader bergaya controller hitam
struct WheelLook : LookAndFeel_V4 {
    int getSliderThumbRadius(Slider&) override { return 14; }
    void drawLinearSlider(Graphics& g, int x, int y, int w, int h, float pos, float, float,
                          Slider::SliderStyle, Slider& s) override {
        Rectangle<float> a((float) x, (float) y - 12, (float) w, (float) h + 24);
        const float cx = a.getCentreX();
        if (s.getName() == "fader") {
            g.setColour(Colour(0xff6b6f75));
            for (int i = 0; i <= 8; ++i) { const float ty = y + h * i / 8.0f; g.fillRect(cx - 18, ty, 8.0f, 1.0f); g.fillRect(cx + 10, ty, 8.0f, 1.0f); }
            g.setColour(Colours::black); g.fillRoundedRectangle(cx - 3, a.getY(), 6, a.getHeight(), 3);
            Rectangle<float> cap(cx - 15, pos - 9, 30, 18);
            g.setGradientFill(ColourGradient(Colour(0xff6a6e74), cx, cap.getY(), Colour(0xff17181b), cx, cap.getBottom(), false));
            g.fillRoundedRectangle(cap, 3);
            g.setColour(Colours::white); g.fillRect(cx - 12, pos - 1, 24.0f, 2.0f);
            return;
        }
        g.setColour(Colour(0xff050506)); g.fillRoundedRectangle(a, a.getWidth() * 0.5f);
        g.setColour(Colour(0xff55595f)); g.drawRoundedRectangle(a, a.getWidth() * 0.5f, 1.5f);
        auto wheel = a.reduced(7, 6);
        ColourGradient body(Colour(0xff0b0c0e), cx, wheel.getY(), Colour(0xff0b0c0e), cx, wheel.getBottom(), false);
        body.addColour(0.4, Colour(0xff4a4d53));
        g.setGradientFill(body); g.fillRoundedRectangle(wheel, 9);
        Rectangle<float> dimple(cx - 11, pos - 11, 22, 22);
        g.setGradientFill(ColourGradient(Colour(0xff08090a), cx, dimple.getY(), Colour(0xff8a8f96), cx, dimple.getBottom(), false));
        g.fillEllipse(dimple);
    }
};

struct MainComp : AudioAppComponent, MidiInputCallback {
    OwnedArray<Slot> slots;
    int current = 0, learnTarget = -1;
    bool learning = false, learnPads = false, rightClick = false;
    int map[NT];                       // -1 kosong, 0..127 = CC, 1000+nada = note
    CriticalSection lock, mapLock;
    MidiMessageCollector collector;
    MidiKeyboardState keys;
    MidiKeyboardComponent piano { keys, MidiKeyboardComponent::horizontalKeyboard };
    WheelLook look;
    Slider bend, mod, fader;
    TextButton learn16 { "LEARN 16 PAD" };
    TextButton learn { "LEARN" }, clear { "CLEAR" }, audioBtn { "AUDIO / MIDI" };
    OwnedArray<TextButton> pads;
    Label info;
    VST3PluginFormat vst3;
    std::unique_ptr<FileChooser> chooser;
    ApplicationProperties props;
    std::atomic<float> gain { 0.8f }, modValue { 0.0f }, bendValue { 0.0f };
    double rate = 44100, lfo = 0; int block = 512;
    HeapBlock<float> inter;
    Colour padColour[NP];
    std::atomic<float> fx[5];
    std::atomic<bool> cable[3][3];
    AudioBuffer<float> dry, dBus, rBus, delayLine;
    Reverb reverb; int delayPos = 0;
    std::unique_ptr<Popup> colourWin, fxWin, wireWin;

    MainComp() {
        PropertiesFile::Options o; o.applicationName = "V Instrument"; o.filenameSuffix = "settings";
        o.folderName = "V Instrument"; o.osxLibrarySubFolder = "Application Support";
        props.setStorageParameters(o);
        auto* p = props.getUserSettings();
        for (int i = 0; i < NT; ++i) map[i] = p->getIntValue("pm" + String(i), -1);
        for (int i = 0; i < 5; ++i) {
            fx[i] = (float) p->getDoubleValue("fx" + String(i), fxDefaults[i]);
        }
        for (int i = 0; i < NP; ++i)
            padColour[i] = Colour::fromString(p->getValue("pad" + String(i), Colour(padDefault).toString()));
        for (int a = 0; a < 3; ++a) for (int b = 0; b < 3; ++b)
            cable[a][b] = p->getBoolValue("cable" + String(a) + String(b), a == b);

        for (int i = 0; i < NP; ++i) {
            auto* s = slots.add(new Slot()); s->path = p->getValue("slot" + String(i));
            auto* b = pads.add(new TextButton()); addAndMakeVisible(b);
            b->setTriggeredOnMouseDown(false);
            b->addMouseListener(this, false);
            b->onClick = [this, i] { if (rightClick) return; if (learning) { if (!learnPads) arm(tSlot + i); return; }
                const bool again = i == current && slots[i]->loaded();
                select(i, true);
                if (again) listMenu(i);
            };
        }
        auto setup = [this](Slider& s, const String& name, double lo, double hi, double v) {
            s.setName(name); s.setSliderStyle(Slider::LinearVertical);
            s.setTextBoxStyle(Slider::NoTextBox, true, 0, 0);
            s.setRange(lo, hi); s.setValue(v, dontSendNotification);
            s.setLookAndFeel(&look); addAndMakeVisible(s);
        };
        setup(bend, "bend", -1, 1, 0); setup(mod, "mod", 0, 127, 0);
        setup(fader, "fader", 0, 1, p->getDoubleValue("gain", 0.8));
        gain = (float) fader.getValue();
        bend.onValueChange = [this] { send(MidiMessage::pitchWheel(1, jlimit(0, 16383, 8192 + roundToInt(bend.getValue() * 8192)))); };
        bend.onDragEnd = [this] { bend.setValue(0); };
        mod.onValueChange = [this] { send(MidiMessage::controllerEvent(1, 1, roundToInt(mod.getValue()))); };
        fader.onValueChange = [this] { if (learning && !learnPads) arm(tFader); gain = (float) fader.getValue(); };

        learn.setClickingTogglesState(true);
        learn.setColour(TextButton::buttonOnColourId, Colours::orange);
        learn16.setClickingTogglesState(true);
        learn16.setColour(TextButton::buttonOnColourId, Colours::orange);
        learn16.onClick = [this] {
            const ScopedLock l(mapLock);
            learnPads = learning = learn16.getToggleState();
            learn.setToggleState(false, dontSendNotification);
            if (learnPads) for (int i = tSlot; i < NT; ++i) map[i] = -1;
            learnTarget = learnPads ? tSlot : -1;
            info.setText(learnPads ? "Tekan tombol untuk pad 1" : "", dontSendNotification);
        };
        learn.onClick = [this] {
            learnPads = false; learn16.setToggleState(false, dontSendNotification);
            learning = learn.getToggleState(); learnTarget = -1;
            info.setText(learning ? "Klik tujuan..." : "", dontSendNotification);
        };
        clear.onClick = [this] { { const ScopedLock l(mapLock); for (int& m : map) m = -1; } info.setText("Mapping dihapus", dontSendNotification); };
        audioBtn.onClick = [this] {
            auto* sel = new AudioDeviceSelectorComponent(deviceManager, 0, 0, 2, 2, true, false, true, false);
            sel->setSize(500, 450);
            DialogWindow::LaunchOptions d; d.content.setOwned(sel); d.dialogTitle = "Audio / MIDI";
            d.launchAsync();
        };
        for (Component* c : { (Component*) &learn16, (Component*) &learn, (Component*) &clear,
                              (Component*) &audioBtn, (Component*) &info, (Component*) &piano })
            addAndMakeVisible(c);
        info.setJustificationType(Justification::centred);
        info.setFont(Font(12.0f));
        piano.setAvailableRange(36, 101);          // 66 key: C2 - F7
        piano.setScrollButtonsVisible(false);

        setSize(1400, 640);
        auto xml = p->getXmlValue("audio");
        setAudioChannels(0, 2, xml.get());
        for (auto& d : MidiInput::getAvailableDevices()) deviceManager.setMidiInputDeviceEnabled(d.identifier, true);
        deviceManager.addMidiInputDeviceCallback({}, this);
        current = jlimit(0, NP - 1, p->getIntValue("current", 0));
        for (int i = 0; i < NP; ++i) refresh(i);
        info.setText("Memuat instrumen...", dontSendNotification);
        Timer::callAfterDelay(300, [self = Component::SafePointer<MainComp>(this)] {
            if (!self) return;
            self->select(self->current, false);
            if (self->info.getText() == "Memuat instrumen...") self->info.setText("", dontSendNotification);
        });
       #if JUCE_WINDOWS
        const auto link = File::getSpecialLocation(File::userDesktopDirectory).getChildFile("V Instrument.lnk");
        if (!link.existsAsFile())
            File::getSpecialLocation(File::currentExecutableFile).createShortcut("V Instrument", link);
       #endif
    }

    ~MainComp() override {
        deviceManager.removeMidiInputDeviceCallback({}, this);
        save();
        shutdownAudio();
        for (auto* s : { &bend, &mod, &fader }) s->setLookAndFeel(nullptr);
    }

    void save() {
        auto* p = props.getUserSettings();
        if (auto x = deviceManager.createStateXml()) p->setValue("audio", x.get());
        for (int i = 0; i < NT; ++i) p->setValue("pm" + String(i), map[i]);
        for (int i = 0; i < slots.size(); ++i) p->setValue("slot" + String(i), slots[i]->path);
        p->setValue("current", current); p->setValue("gain", fader.getValue());

        for (int i = 0; i < NP; ++i) p->setValue("pad" + String(i), padColour[i].toString());
        for (int i = 0; i < 5; ++i) { p->setValue("fx" + String(i), (double) fx[i].load()); }
        for (int a = 0; a < 3; ++a) for (int b = 0; b < 3; ++b) p->setValue("cable" + String(a) + String(b), (bool) cable[a][b]);
        for (int i = 0; i < slots.size(); ++i)
            if (slots[i]->vst) {
                MemoryBlock state; slots[i]->vst->getStateInformation(state);
                p->setValue("state" + String(i), state.toBase64Encoding());
            }
        p->saveIfNeeded();
    }

    template <typename Make> void open(std::unique_ptr<Popup>& w, const String& title, Make make) {
        if (!w) w = std::make_unique<Popup>(title, make());
        w->setVisible(true); w->toFront(true);
    }

    void listMenu(int i) {
        const auto files = vst3.searchPathsForPlugins(vst3.getDefaultLocationsToSearch(), true, false);
        PopupMenu m; m.addSectionHeader("Daftar VST3");
        for (int n = 0; n < files.size(); ++n) m.addItem(n + 1, File(files[n]).getFileNameWithoutExtension());
        m.addSeparator(); m.addItem(10000, "Pilih file SF2 / VST3...");
        m.showMenuAsync(PopupMenu::Options().withTargetComponent(pads[i]), [this, i, files](int r) {
            if (r == 10000) browse(i);
            else if (r > 0) load(i, File(files[r - 1]));
        });
    }

    void editMenu(int i) {
        PopupMenu m;
        m.addItem(1, "Open GUI", slots[i]->vst != nullptr || slots[i]->path.endsWithIgnoreCase(".vst3"));
        m.addItem(2, "Ganti dari daftar VST");
        m.addItem(3, "Ganti dari file...");
        m.addItem(4, "Kosongkan pad", slots[i]->path.isNotEmpty());
        m.addSeparator();
        m.addItem(5, "Reverb / Delay");
        m.addItem(6, "Wiring kabel modular");
        m.addItem(7, "Edit warna pad");
        m.addItem(8, "Simpan");
        m.showMenuAsync(PopupMenu::Options().withTargetComponent(pads[i]), [this, i](int r) {
            if (r == 1) openGui(i);
            if (r == 2) listMenu(i);
            if (r == 3) browse(i);
            if (r == 4) unload(i);
            if (r == 5) open(fxWin, "Reverb / Delay", [this] { return new FxPanel(fx); });
            if (r == 6) open(wireWin, "Wiring Modular", [this] { return new WiringPanel(cable); });
            if (r == 7) {
                colourWin.reset();
                open(colourWin, "Warna Pad " + String(i + 1), [this, i] { return new ColourPanel(padColour[i], [this, i] { refresh(i); }); });
            }
            if (r == 8) { save(); info.setText("Tersimpan", dontSendNotification); }
        });
    }

    void openGui(int i) {
        if (!slots[i]->vst) select(i, false);     // muat dulu
        auto& s = *slots[i];
        if (!s.vst) return;
        open(s.editor, s.vst->getName(), [&s]() -> Component* {
            if (s.vst->hasEditor()) if (auto* e = s.vst->createEditorIfNeeded()) return e;
            return new GenericAudioProcessorEditor(*s.vst);
        });
    }

    void unload(int i) {
        auto& s = *slots[i];
        s.editor.reset();
        {
            const ScopedLock l(lock);
            if (s.sf) tsf_close(s.sf);
            s.sf = nullptr; s.vst.reset(); s.path.clear();
        }
        props.getUserSettings()->removeValue("state" + String(i));
        refresh(i);
    }

    void send(MidiMessage m) { m.setTimeStamp(Time::getMillisecondCounterHiRes() * 0.001); apply(m); collector.addMessageToQueue(m); }
    void apply(const MidiMessage& m) {
        if (m.isPitchWheel()) bendValue = (m.getPitchWheelValue() - 8192) / 8192.0f;
        if (m.isControllerOfType(1)) modValue = m.getControllerValue() / 127.0f;
    }

    void arm(int target) {
        learnTarget = target;
        info.setText("Gerakkan kontrol MIDI...", dontSendNotification);
    }

    void handleIncomingMidiMessage(MidiInput*, const MidiMessage& m) override {
        const int code = m.isController() ? m.getControllerNumber() : m.isNoteOnOrOff() ? 1000 + m.getNoteNumber() : -1;
        const bool press = m.isNoteOn() || (m.isController() && m.getControllerValue() > 0);
        Component::SafePointer<MainComp> self(this);
        if (code >= 0 && code != 1) {
            const ScopedLock l(mapLock);
            if (learning && learnTarget >= 0 && press) {
                if (learnPads) {
                    for (int t = tSlot; t < learnTarget; ++t) if (map[t] == code) return;
                    for (int& x : map) if (x == code) x = -1;
                    map[learnTarget] = code;
                    const int nextPad = ++learnTarget - tSlot;
                    if (nextPad == NP) learnTarget = -1;
                    MessageManager::callAsync([self, nextPad] {
                        if (!self) return;
                        if (nextPad < NP) { self->info.setText("Tekan tombol untuk pad " + String(nextPad + 1), dontSendNotification); return; }
                        self->learning = self->learnPads = false;
                        self->learn16.setToggleState(false, dontSendNotification);
                        self->info.setText("16 pad tersimpan", dontSendNotification);
                    });
                    return;
                }
                for (int& x : map) if (x == code) x = -1;
                map[learnTarget] = code; learnTarget = -1;
                MessageManager::callAsync([self] { if (self) self->info.setText("Tersimpan. Klik tujuan lain.", dontSendNotification); });
                return;
            }
            for (int t = 0; t < NT; ++t)
                if (map[t] == code) {
                    const int value = m.isController() ? m.getControllerValue() : 0;
                    if (press || t == tFader)
                        MessageManager::callAsync([self, t, value] {
                            if (!self) return;
                            if (t == tFader) self->fader.setValue(value / 127.0);
                            else self->select(t - tSlot, false);
                        });
                    return;                     // kontrol yang dipetakan tidak ikut berbunyi
                }
        }
        apply(m); collector.addMessageToQueue(m);
        if (m.isPitchWheel() || m.isControllerOfType(1))
            MessageManager::callAsync([self] {
                if (!self) return;
                self->bend.setValue(self->bendValue.load(), dontSendNotification);
                self->mod.setValue(self->modValue * 127.0f, dontSendNotification);
            });
    }

    void silence(Slot& s) {
        if (s.sf) tsf_note_off_all(s.sf);
        if (s.vst) {
            AudioBuffer<float> b(jmax(2, s.vst->getTotalNumInputChannels(), s.vst->getTotalNumOutputChannels()), block);
            MidiBuffer midi; b.clear();
            midi.addEvent(MidiMessage::controllerEvent(1, 64, 0), 0);
            midi.addEvent(MidiMessage::allNotesOff(1), 0);
            s.vst->processBlock(b, midi);
        }
    }

    void select(int i, bool mayBrowse) {
        const int old = current;
        { const ScopedLock l(lock); if (i != current) silence(*slots[current]); current = i; }
        refresh(old); refresh(i); repaint();
        auto& s = *slots[i];
        if (s.loaded()) { expression(i); return; }
        if (s.path.isNotEmpty()) load(i, File(s.path));
        else if (mayBrowse) listMenu(i);
    }

    void expression(int i) {
        auto& s = *slots[i];
        if (i != current || !s.vst) return;
        if (s.vst->getName().containsIgnoreCase("SWAM") || s.path.containsIgnoreCase("SWAM"))
            send(MidiMessage::controllerEvent(1, 11, 100));
    }

    void swapPads(int a, int b) {
        colourWin.reset();
        auto* p = props.getUserSettings();
        const String sa = p->getValue("state" + String(a)), sb = p->getValue("state" + String(b));
        p->setValue("state" + String(a), sb); p->setValue("state" + String(b), sa);
        {
            const ScopedLock l(lock);
            slots.swap(a, b);
            if (current == a) current = b; else if (current == b) current = a;
        }
        std::swap(padColour[a], padColour[b]);
        refresh(a); refresh(b); save();
    }

    void mouseUp(const MouseEvent& e) override {
        if (e.mods.isPopupMenu() || e.getDistanceFromDragStart() < 12) return;
        const auto point = e.getEventRelativeTo(this).getPosition();
        for (int a = 0; a < pads.size(); ++a)
            if (e.eventComponent == pads[a])
                for (int b = 0; b < pads.size(); ++b)
                    if (a != b && pads[b]->getBounds().contains(point)) { swapPads(a, b); return; }
    }

    void browse(int i) {
        chooser = std::make_unique<FileChooser>("Pilih instrumen (SF2 / VST3)", File(), "*.sf2;*.vst3");
        chooser->launchAsync(FileBrowserComponent::openMode | FileBrowserComponent::canSelectFiles,
                             [this, i](const FileChooser& c) { if (c.getResult().exists()) load(i, c.getResult()); });
    }

    void load(int i, const File& file) {
        tsf* sf = nullptr; std::unique_ptr<AudioPluginInstance> vst;
        if (file.hasFileExtension("sf2")) {
            sf = tsf_load_filename(file.getFullPathName().toRawUTF8());
            if (sf) { tsf_set_output(sf, TSF_STEREO_INTERLEAVED, (int) rate, 0); tsf_channel_set_presetnumber(sf, 0, 0, 0); }
        } else {
            OwnedArray<PluginDescription> found; vst3.findAllTypesForFile(found, file.getFullPathName());
            String error;
            for (auto* d : found)
                if (d->isInstrument) { vst = vst3.createInstanceFromDescription(*d, rate, block, error); break; }
            if (vst) vst->prepareToPlay(rate, block);
        }
        if (!sf && !vst) { info.setText("Gagal memuat file", dontSendNotification); return; }
        const bool same = file.getFullPathName() == slots[i]->path;
        auto* p = props.getUserSettings();
        if (vst && same && !vst->getName().containsIgnoreCase("SWAM")) {
            MemoryBlock state;
            if (state.fromBase64Encoding(p->getValue("state" + String(i))))
                vst->setStateInformation(state.getData(), (int) state.getSize());
        } else if (!same) p->removeValue("state" + String(i));
        slots[i]->editor.reset();
        {
            const ScopedLock l(lock);
            auto& s = *slots[i];
            if (s.sf) tsf_close(s.sf);
            s.sf = sf; s.vst = std::move(vst); s.path = file.getFullPathName();
        }
        refresh(i);
        expression(i);
        Timer::callAfterDelay(1000, [self = Component::SafePointer<MainComp>(this), i] { if (self) self->expression(i); });
    }

    void mouseDown(const MouseEvent& e) override {
        rightClick = e.mods.isPopupMenu();
        if (rightClick)
            for (int i = 0; i < pads.size(); ++i) if (e.eventComponent == pads[i]) editMenu(i);
    }

    void refresh(int i) {
        const auto& path = slots[i]->path;
        auto* b = pads[i];
        b->setButtonText(path.isEmpty() ? String(i + 1) : File(path).getFileNameWithoutExtension());
        b->setColour(TextButton::buttonColourId, i == current ? padColour[i].brighter(0.5f) : padColour[i]);
        b->setColour(TextButton::textColourOffId, b->findColour(TextButton::buttonColourId).contrasting(1.0f));
        b->setColour(ComboBox::outlineColourId, i == current ? Colours::white : Colours::black);
    }

    void prepareToPlay(int n, double r) override {
        const ScopedLock l(lock);
        block = n; rate = r; inter.calloc((size_t) n * 2);
        collector.reset(r);
        dry.setSize(2, n); dBus.setSize(2, n); rBus.setSize(2, n);
        delayLine.setSize(2, (int) r + 1); delayLine.clear(); delayPos = 0;
        reverb.setSampleRate(r); reverb.reset();
        for (auto* s : slots) {
            if (s->sf) tsf_set_output(s->sf, TSF_STEREO_INTERLEAVED, (int) r, 0);
            if (s->vst) s->vst->prepareToPlay(r, n);
        }
    }
    void releaseResources() override {}

    void getNextAudioBlock(const AudioSourceChannelInfo& info_) override {
        info_.clearActiveBufferRegion();
        MidiBuffer midi;
        const int n = jmin(info_.numSamples, block);
        collector.removeNextBlockOfMessages(midi, n);
        keys.processNextMidiBuffer(midi, 0, n, true);
        const ScopedTryLock l(lock);
        if (!l.isLocked()) return;
        auto& s = *slots[current];
        auto& out = *info_.buffer;
        if (s.sf) {
            for (const auto meta : midi) {
                const auto m = meta.getMessage();
                if (m.isNoteOn()) tsf_channel_note_on(s.sf, 0, m.getNoteNumber(), m.getFloatVelocity());
                else if (m.isNoteOff()) tsf_channel_note_off(s.sf, 0, m.getNoteNumber());
                else if (m.isController()) tsf_channel_midi_control(s.sf, 0, m.getControllerNumber(), m.getControllerValue());
            }
            // TSF tidak punya vibrato mod wheel, jadi dibuat lewat LFO pada pitch
            lfo += MathConstants<double>::twoPi * 5.5 * n / rate;
            const float pitch = bendValue + (float) std::sin(lfo) * modValue * 0.2f;
            tsf_channel_set_pitchwheel(s.sf, 0, jlimit(0, 16383, 8192 + roundToInt(pitch * 8191)));
            tsf_render_float(s.sf, inter.get(), n, 0);
            for (int c = 0; c < out.getNumChannels(); ++c)
                for (int i = 0; i < n; ++i) out.setSample(c, info_.startSample + i, inter[i * 2 + (c & 1)]);
        } else if (s.vst) {
            AudioBuffer<float> b(jmax(2, s.vst->getTotalNumInputChannels(), s.vst->getTotalNumOutputChannels()), n);
            b.clear();
            s.vst->processBlock(b, midi);
            for (int c = 0; c < out.getNumChannels(); ++c) out.copyFrom(c, info_.startSample, b, c & 1, 0, n);
        }
        effects(out, info_.startSample, n);
        out.applyGain(info_.startSample, n, gain);
    }

    void effects(AudioBuffer<float>& out, int start, int n) {
        const int chans = jmin(2, out.getNumChannels());
        for (int c = 0; c < 2; ++c) dry.copyFrom(c, 0, out, jmin(c, chans - 1), start, n);
        out.clear(start, n); dBus.clear(); rBus.clear();
        auto mix = [n](AudioBuffer<float>& to, int at, const AudioBuffer<float>& src) {
            for (int c = 0; c < jmin(2, to.getNumChannels()); ++c) to.addFrom(c, at, src, c, 0, n);
        };
        if (cable[0][0]) mix(dBus, 0, dry);
        if (cable[0][1]) mix(rBus, 0, dry);
        if (cable[0][2]) mix(out, start, dry);

        auto runDelay = [&] {
            const int len = delayLine.getNumSamples();
            const int d = jlimit(1, len - 1, (int) (fx[0] * rate));
            for (int i = 0; i < n; ++i) {
                for (int c = 0; c < 2; ++c) {
                    const float in = dBus.getSample(c, i);
                    const float echo = delayLine.getSample(c, (delayPos - d + len) % len);
                    delayLine.setSample(c, delayPos, in + echo * fx[1]);
                    dBus.setSample(c, i, in + echo * fx[2]);
                }
                delayPos = (delayPos + 1) % len;
            }
        };
        auto runReverb = [&] {
            Reverb::Parameters q;
            q.roomSize = fx[3]; q.wetLevel = fx[4] * 0.33f; q.dryLevel = 0.5f * (1.0f - fx[4] * 0.5f);
            reverb.setParameters(q);
            reverb.processStereo(rBus.getWritePointer(0), rBus.getWritePointer(1), n);
        };
        if (cable[2][0]) {                      // reverb -> delay
            runReverb(); mix(dBus, 0, rBus);
            if (cable[2][2]) mix(out, start, rBus);
            runDelay();
            if (cable[1][2]) mix(out, start, dBus);
        } else {                                // delay -> reverb
            runDelay();
            if (cable[1][1]) mix(rBus, 0, dBus);
            if (cable[1][2]) mix(out, start, dBus);
            runReverb();
            if (cable[2][2]) mix(out, start, rBus);
        }
    }

    void panel(Graphics& g, Rectangle<int> r, const String& title) {
        g.setColour(Colour(0xffaab4be)); g.fillRoundedRectangle(r.toFloat(), 5);
        g.setColour(Colour(0xff39424c)); g.fillRoundedRectangle(r.reduced(4).withTrimmedTop(22).toFloat(), 4);
        g.setColour(Colour(0xff14181c)); g.setFont(Font(14.0f, Font::bold));
        g.drawText(title, r.withHeight(27), Justification::centred);
    }

    void paint(Graphics& g) override {
        g.fillAll(Colour(0xff9c1026));
        g.setColour(Colour(0xff76091b)); g.fillRect(0, 436, getWidth(), 12);
        g.setColour(Colours::white); g.setFont(Font(34.0f, Font::bold | Font::italic));
        g.drawText("V Instrument", getWidth() - 300, 12, 280, 40, Justification::right);
        panel(g, { 14, 56, 230, 132 }, "MIDI LEARN");
        g.setColour(Colour(0xff1b1c1f)); g.fillRoundedRectangle(14, 194, 230, 236, 10);
        g.setColour(Colours::white); g.setFont(Font(11.0f, Font::bold));
        g.drawText("PITCH", 20, 406, 70, 18, Justification::centred);
        g.drawText("MOD", 94, 406, 70, 18, Justification::centred);
        g.drawText("FADER", 168, 406, 70, 18, Justification::centred);
    }

    void resized() override {
        audioBtn.setBounds(69, 16, 120, 30);              // tengah, di atas MIDI learn
        learn.setBounds(24, 86, 100, 28); clear.setBounds(134, 86, 100, 28);
        learn16.setBounds(24, 119, 210, 28); info.setBounds(20, 151, 218, 28);
        bend.setBounds(30, 214, 50, 184); mod.setBounds(104, 214, 50, 184); fader.setBounds(178, 214, 50, 184);
        for (int i = 0; i < pads.size(); ++i) pads[i]->setBounds(260 + (i % 4) * 282, 64 + (i / 4) * 92, 272, 84);
        piano.setBounds(14, 448, getWidth() - 28, 180);
        piano.setKeyWidth((float) piano.getWidth() / 39.0f);   // 39 tuts putih
    }
};

struct App : JUCEApplication {
    struct Window : DocumentWindow {
        Window() : DocumentWindow("V Instrument", Colour(0xff9c1026), DocumentWindow::minimiseButton | DocumentWindow::closeButton) {
            setUsingNativeTitleBar(true);
            setContentOwned(new MainComp(), true);
            setIcon(makeIcon(256));
            centreWithSize(getWidth(), getHeight());
            setVisible(true);
            if (auto* peer = getPeer()) peer->setIcon(makeIcon(256));
        }
        void closeButtonPressed() override { JUCEApplication::getInstance()->systemRequestedQuit(); }
    };
    std::unique_ptr<Window> window;
    const String getApplicationName() override { return "V Instrument"; }
    const String getApplicationVersion() override { return "1.0"; }
    void initialise(const String&) override { window = std::make_unique<Window>(); }
    void shutdown() override { window = nullptr; }
};
START_JUCE_APPLICATION(App)
