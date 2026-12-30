// V Instrument - bank memori instrumen (SF2 / VST3) bergaya stage keyboard
#include <juce_audio_utils/juce_audio_utils.h>
#define TSF_IMPLEMENTATION
#include <tsf.h>
using namespace juce;

static const char* bankNames[] = { "PIANO", "GUITAR", "SWAM", "ORGAN", "BRASS", "SYNTH", "ETNIK" };
constexpr int NB = 7, NS = 4, tPrev = 0, tNext = 1, tFader = 2, tSlot = 3, NT = tSlot + NB * NS;

static Image makeIcon(int s) {
    Image im(Image::ARGB, s, s, true); Graphics g(im);
    g.setColour(Colour(0xffc4122f)); g.fillRoundedRectangle(0, 0, (float) s, (float) s, s * 0.18f);
    g.setColour(Colours::white); g.setFont(Font(s * 0.82f, Font::bold));
    g.drawText("V", 0, 0, s, s, Justification::centred);
    return im;
}

struct Slot {
    String path, name, state;                      // state = preset VST (base64)
    std::atomic<float> reverb { 0.0f }, delay { 0.0f };
    std::unique_ptr<AudioPluginInstance> vst;
    tsf* sf = nullptr;
    ~Slot() { if (sf) tsf_close(sf); }
    bool swam = false;
    std::atomic<bool> needExpr { false };          // kirim expression di blok audio berikutnya
    bool loaded() const { return sf != nullptr || vst != nullptr; }
};

struct WheelLook : LookAndFeel_V4 {
    void drawLinearSlider(Graphics& g, int x, int y, int w, int h, float pos, float, float,
                          Slider::SliderStyle, Slider& s) override {
        const bool fader = s.getName() == "fader";
        Rectangle<float> track((float) x, (float) y, (float) w, (float) h);
        g.setColour(Colour(0xff15171a));
        g.fillRoundedRectangle(fader ? track.withSizeKeepingCentre(6, track.getHeight()) : track.reduced(6, 0), 5);
        if (!fader) {
            g.setColour(Colour(0xff555a60));
            for (int i = y + 8; i < y + h; i += 9) g.fillRect(x + 9, i, w - 18, 2);
        }
        g.setColour(Colour(0xffeceae4));
        g.fillRoundedRectangle((float) x + 4, pos - 9, (float) w - 8, 18, 3);
        g.setColour(Colour(0xffc4122f)); g.fillRect((float) x + 4, pos - 1, (float) w - 8, 2.0f);
    }
};

struct Popup : DocumentWindow {
    Popup(const String& t, Component* c) : DocumentWindow(t, Colour(0xff2b3138), DocumentWindow::closeButton) {
        setUsingNativeTitleBar(true); setContentOwned(c, true);
        centreWithSize(getWidth(), getHeight()); setVisible(true);
    }
    void closeButtonPressed() override { setVisible(false); }
};

// Panel edit: knob delay & reverb, kabel modular ke soundcard, tombol save
struct EditPanel : Component {
    Slot& slot; String card;
    Slider dly, rev;
    TextButton gui { "BUKA GUI VST" }, save { "SAVE" };

    EditPanel(Slot& sl, const String& soundcard) : slot(sl), card(soundcard) {
        auto knob = [this](Slider& k, std::atomic<float>& target) {
            k.setSliderStyle(Slider::RotaryHorizontalVerticalDrag);
            k.setTextBoxStyle(Slider::TextBoxBelow, true, 60, 20);
            k.setRange(0, 100, 1); k.setValue(target * 100.0f, dontSendNotification);
            k.onValueChange = [this, &k, &target] { target = (float) k.getValue() / 100.0f; save.setButtonText("SAVE"); repaint(); };
            addAndMakeVisible(k);
        };
        knob(dly, slot.delay); knob(rev, slot.reverb);
        addAndMakeVisible(gui); addAndMakeVisible(save);
        setSize(640, 430);
    }
    void resized() override {
        dly.setBounds(180, 36, 110, 120); rev.setBounds(350, 36, 110, 120);
        gui.setBounds(20, 380, 150, 34); save.setBounds(470, 380, 150, 34);
    }
    static void cable(Graphics& g, Point<float> a, Point<float> b, Colour c) {
        Path p; p.startNewSubPath(a);
        p.cubicTo(a.translated(10, 85), b.translated(-10, 85), b);
        g.setColour(Colours::black.withAlpha(0.5f)); g.strokePath(p, PathStrokeType(8.0f));
        g.setColour(c); g.strokePath(p, PathStrokeType(5.0f));
        for (auto pt : { a, b }) {
            g.setColour(Colour(0xffd0d4d8)); g.fillEllipse(Rectangle<float>(16, 16).withCentre(pt));
            g.setColour(c); g.fillEllipse(Rectangle<float>(8, 8).withCentre(pt));
        }
    }
    void paint(Graphics& g) override {
        g.fillAll(Colour(0xff23282e));
        g.setColour(Colours::white); g.setFont(Font(15.0f, Font::bold));
        g.drawText("DELAY", 180, 12, 110, 22, Justification::centred);
        g.drawText("REVERB", 350, 12, 110, 22, Justification::centred);
        const String titles[] = { "VST", "DELAY", "REVERB", "SOUNDCARD" };
        const String subs[] = { File(slot.path).getFileNameWithoutExtension(), String(roundToInt(slot.delay * 100)) + "%",
                                String(roundToInt(slot.reverb * 100)) + "%", card };
        for (int i = 0; i < 4; ++i) {
            const Rectangle<int> r(20 + i * 160, 190, 120, 90);
            g.setColour(Colour(0xffaab4be)); g.fillRoundedRectangle(r.toFloat(), 6);
            g.setColour(Colour(0xff14181c)); g.setFont(Font(14.0f, Font::bold));
            g.drawText(titles[i], r.withHeight(30), Justification::centred);
            g.setFont(Font(12.0f));
            g.drawFittedText(subs[i], r.reduced(6).withTrimmedTop(24).withTrimmedBottom(16), Justification::centred, 2);
        }
        const Colour colours[] = { Colours::orange, Colours::deepskyblue, Colours::limegreen };
        for (int i = 0; i < 3; ++i)
            cable(g, { 120.0f + i * 160, 270.0f }, { 200.0f + i * 160, 270.0f }, colours[i]);
    }
};

struct MainComp : AudioAppComponent, MidiInputCallback {
    OwnedArray<Slot> slots;
    int current = 0, learnTarget = -1;
    bool learning = false, rightClick = false;
    int map[NT];                       // -1 kosong, 0..127 = CC, 1000+nada = note
    CriticalSection lock, mapLock;
    MidiMessageCollector collector;
    MidiKeyboardState keys;
    MidiKeyboardComponent piano { keys, MidiKeyboardComponent::horizontalKeyboard };
    WheelLook look;
    Slider bend, mod, fader;
    ArrowButton prev { "prev", 0.5f, Colours::white }, next { "next", 0.0f, Colours::white };
    TextButton learn { "LEARN" }, clear { "CLEAR" }, audioBtn { "AUDIO / MIDI" };
    OwnedArray<TextButton> pads;
    Label info;
    VST3PluginFormat vst3;
    std::unique_ptr<FileChooser> chooser;
    ApplicationProperties props;
    std::atomic<float> gain { 0.8f }, modValue { 0.0f }, bendValue { 0.0f };
    double rate = 44100, lfo = 0; int block = 512;
    HeapBlock<float> inter;
    juce::Reverb reverbFx;
    AudioBuffer<float> echo;
    int echoPos = 0;
    static constexpr int exprAwal = 100;           // nilai expression SWAM saat dibuka (0..127)
    std::atomic<int> expr { exprAwal };            // mengikuti pedal/slider CC11 bila digerakkan
    std::unique_ptr<Popup> editWin, pluginWin;

    MainComp() {
        PropertiesFile::Options o; o.applicationName = "V Instrument"; o.filenameSuffix = "settings";
        o.folderName = "V Instrument"; o.osxLibrarySubFolder = "Application Support";
        props.setStorageParameters(o);
        auto* p = props.getUserSettings();
        for (int i = 0; i < NT; ++i) map[i] = p->getIntValue("map" + String(i), -1);

        for (int i = 0; i < NB * NS; ++i) {
            auto* s = slots.add(new Slot()); s->path = p->getValue("slot" + String(i));
            s->name = p->getValue("name" + String(i)); s->state = p->getValue("state" + String(i));
            s->reverb = (float) p->getDoubleValue("rev" + String(i)); s->delay = (float) p->getDoubleValue("dly" + String(i));
            auto* b = pads.add(new TextButton()); addAndMakeVisible(b);
            b->setTriggeredOnMouseDown(false);
            b->addMouseListener(this, false);
            b->onClick = [this, i] { if (rightClick) return; if (learning) { arm(tSlot + i); return; }
                const bool again = i == current;
                select(i);
                if (again || !slots[i]->loaded()) vstMenu(i);      // slot kosong / klik ulang = daftar VST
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
        fader.onValueChange = [this] { if (learning) arm(tFader); gain = (float) fader.getValue(); };

        prev.onClick = [this] { if (learning) arm(tPrev); else step(-1); };
        next.onClick = [this] { if (learning) arm(tNext); else step(1); };
        learn.setClickingTogglesState(true);
        learn.setColour(TextButton::buttonOnColourId, Colours::orange);
        learn.onClick = [this] {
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
        for (Component* c : { (Component*) &prev, (Component*) &next, (Component*) &learn, (Component*) &clear,
                              (Component*) &audioBtn, (Component*) &info, (Component*) &piano })
            addAndMakeVisible(c);
        info.setJustificationType(Justification::centred);
        info.setFont(Font(12.0f));
        piano.setAvailableRange(36, 101);          // 66 key: C2 - F7
        piano.setScrollButtonsVisible(false);

        setSize(1400, 640);
        current = jlimit(0, NB * NS - 1, p->getIntValue("current", 0));
        for (int i = 0; i < NB * NS; ++i) refresh(i);
        info.setText("Memuat...", dontSendNotification);
        Timer::callAfterDelay(200, [self = Component::SafePointer<MainComp>(this)] { if (self) self->mulai(); });
       #if JUCE_WINDOWS
        const auto link = File::getSpecialLocation(File::userDesktopDirectory).getChildFile("V Instrument.lnk");
        link.deleteFile();             // selalu arahkan ke versi yang sedang dibuka
            File::getSpecialLocation(File::currentExecutableFile).createShortcut("V Instrument", link);
       #endif
    }

    void mulai() {
        auto xml = props.getUserSettings()->getXmlValue("audio");
        setAudioChannels(0, 2, xml.get());
        pakaiAsio();
        for (auto& d : MidiInput::getAvailableDevices()) deviceManager.setMidiInputDeviceEnabled(d.identifier, true);
        deviceManager.addMidiInputDeviceCallback({}, this);
        if (info.getText() == "Memuat...") info.setText("", dontSendNotification);
        select(current);
    }

    // utamakan ASIO4ALL, kalau tidak ada pakai driver ASIO Focusrite
    void pakaiAsio() {
        for (auto* type : deviceManager.getAvailableDeviceTypes()) {
            if (type->getTypeName() != "ASIO") continue;
            type->scanForDevices();
            const auto names = type->getDeviceNames();
            String pilih;
            for (const char* cari : { "ASIO4ALL", "Focusrite" })
                for (auto& n : names)
                    if (pilih.isEmpty() && n.containsIgnoreCase(cari)) pilih = n;
            if (pilih.isEmpty()) return;
            deviceManager.setCurrentAudioDeviceType("ASIO", true);
            auto setup = deviceManager.getAudioDeviceSetup();
            setup.inputDeviceName = setup.outputDeviceName = pilih;
            setup.useDefaultOutputChannels = true;
            if (deviceManager.setAudioDeviceSetup(setup, true).isNotEmpty()) {
                deviceManager.setCurrentAudioDeviceType("Windows Audio", true);
                info.setText("ASIO gagal dibuka", dontSendNotification);
            }
            return;
        }
    }

    ~MainComp() override {
        closeWindows();
        deviceManager.removeMidiInputDeviceCallback({}, this);
        auto* p = props.getUserSettings();
        if (auto x = deviceManager.createStateXml()) p->setValue("audio", x.get());
        for (int i = 0; i < NT; ++i) p->setValue("map" + String(i), map[i]);
        for (int i = 0; i < slots.size(); ++i) p->setValue("slot" + String(i), slots[i]->path);
        p->setValue("current", current); p->setValue("gain", fader.getValue());
        p->saveIfNeeded();
        shutdownAudio();
        for (auto* s : { &bend, &mod, &fader }) s->setLookAndFeel(nullptr);
    }

    void send(MidiMessage m) { m.setTimeStamp(Time::getMillisecondCounterHiRes() * 0.001); apply(m); collector.addMessageToQueue(m); }
    void apply(const MidiMessage& m) {
        if (m.isPitchWheel()) bendValue = (m.getPitchWheelValue() - 8192) / 8192.0f;
        if (m.isControllerOfType(11)) expr = m.getControllerValue();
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
                            if (t == tPrev) self->step(-1);
                            else if (t == tNext) self->step(1);
                            else if (t == tFader) self->fader.setValue(value / 127.0);
                            else self->select(t - tSlot);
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

    void step(int d) { select(((current / NS + d + NB) % NB) * NS + current % NS); }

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

    void select(int i) {
        const int old = current;
        {
            const ScopedLock l(lock);
            if (i != current) { silence(*slots[current]); reverbFx.reset(); echo.clear(); }
            current = i;
            slots[i]->needExpr = true;
        }
        refresh(old); refresh(i); repaint();
        auto& s = *slots[i];
        if (!s.loaded() && s.path.isNotEmpty()) load(i, File(s.path));
    }

    void vstMenu(int i) {
        const auto found = vst3.searchPathsForPlugins(vst3.getDefaultLocationsToSearch(), true, false);
        PopupMenu m;
        m.addSectionHeader("Pilih VST3");
        for (int k = 0; k < found.size(); ++k)
            m.addItem(k + 1, File(found[k]).getFileNameWithoutExtension(), true, found[k] == slots[i]->path);
        m.addSeparator();
        m.addItem(10000, "Cari file VST3 lain...");
        m.showMenuAsync(PopupMenu::Options().withTargetComponent(pads[i]), [this, i, found](int r) {
            if (r == 10000) browse(i);
            else if (r > 0) load(i, File(found[r - 1]), true);
        });
    }

    void slotMenu(int i) {
        PopupMenu m;
        m.addItem(1, "Edit VST", slots[i]->path.isNotEmpty());
        m.addItem(2, "Ubah nama");
        m.addItem(3, "Ganti VST");
        m.showMenuAsync(PopupMenu::Options().withTargetComponent(pads[i]), [this, i](int r) {
            if (r == 1) edit(i);
            else if (r == 2) rename(i);
            else if (r == 3) vstMenu(i);
        });
    }

    void rename(int i) {
        auto* w = new AlertWindow("Ubah nama", "Nama panel (kosongkan = nama VST):", MessageBoxIconType::NoIcon);
        w->addTextEditor("n", slots[i]->name);
        w->addButton("OK", 1, KeyPress(KeyPress::returnKey));
        w->addButton("Batal", 0, KeyPress(KeyPress::escapeKey));
        w->enterModalState(true, ModalCallbackFunction::create([this, w, i](int r) {
            if (r != 1) return;
            slots[i]->name = w->getTextEditorContents("n").trim();
            props.getUserSettings()->setValue("name" + String(i), slots[i]->name);
            props.saveIfNeeded(); refresh(i);
        }), true);
    }

    void closeWindows() { editWin.reset(); pluginWin.reset(); }

    void edit(int i) {
        select(i);
        auto& s = *slots[i];
        if (!s.loaded()) return;
        closeWindows();
        auto* device = deviceManager.getCurrentAudioDevice();
        auto* panel_ = new EditPanel(s, device != nullptr ? device->getName() : String("(tidak ada)"));
        panel_->gui.setEnabled(s.vst != nullptr && s.vst->hasEditor());
        panel_->gui.onClick = [this, i] {
            pluginWin.reset();
            if (auto* ed = slots[i]->vst->createEditorIfNeeded())
                pluginWin = std::make_unique<Popup>(slots[i]->vst->getName(), ed);
        };
        panel_->save.onClick = [this, i, panel_] { saveSlot(i); panel_->save.setButtonText("TERSIMPAN"); };
        editWin = std::make_unique<Popup>("Edit - " + pads[i]->getButtonText(), panel_);
    }

    void saveSlot(int i) {
        auto& s = *slots[i];
        auto* p = props.getUserSettings();
        if (s.vst) {
            MemoryBlock data; s.vst->getStateInformation(data);
            s.state = data.toBase64Encoding();
        }
        p->setValue("slot" + String(i), s.path); p->setValue("name" + String(i), s.name);
        p->setValue("state" + String(i), s.state);
        p->setValue("rev" + String(i), (double) s.reverb.load()); p->setValue("dly" + String(i), (double) s.delay.load());
        p->saveIfNeeded();
    }

    void browse(int i) {
        chooser = std::make_unique<FileChooser>("Pilih instrumen VST3", File(), "*.vst3");
        chooser->launchAsync(FileBrowserComponent::openMode | FileBrowserComponent::canSelectFiles,
                             [this, i](const FileChooser& c) { if (c.getResult().exists()) load(i, c.getResult(), true); });
    }

    void load(int i, const File& file, bool fresh = false) {   // fresh = VST baru dipilih
        tsf* sf = nullptr; std::unique_ptr<AudioPluginInstance> vst;
        if (file.hasFileExtension("sf2")) {
            sf = tsf_load_filename(file.getFullPathName().toRawUTF8());
            if (sf) { tsf_set_output(sf, TSF_STEREO_INTERLEAVED, (int) rate, 0); tsf_channel_set_presetnumber(sf, 0, 0, 0); }
        } else {
            OwnedArray<PluginDescription> found; vst3.findAllTypesForFile(found, file.getFullPathName());
            String error;
            for (auto* d : found)
                if (d->isInstrument) { vst = vst3.createInstanceFromDescription(*d, rate, block, error); break; }
            if (vst) {
                vst->prepareToPlay(rate, block);
                MemoryBlock data;
                if (!fresh && data.fromBase64Encoding(slots[i]->state))
                    vst->setStateInformation(data.getData(), (int) data.getSize());
            }
        }
        if (!sf && !vst) { info.setText("Gagal memuat file", dontSendNotification); return; }
        closeWindows();                        // tutup GUI sebelum plugin lama dihapus
        {
            const ScopedLock l(lock);
            auto& s = *slots[i];
            if (s.sf) tsf_close(s.sf);
            s.sf = sf; s.vst = std::move(vst); s.path = file.getFullPathName();
            s.swam = file.getFileName().containsIgnoreCase("SWAM");
            s.needExpr = true;
            if (fresh) { s.name.clear(); s.state.clear(); s.reverb = 0.0f; s.delay = 0.0f; }
        }
        if (fresh) saveSlot(i);
        refresh(i);
    }

    void mouseDown(const MouseEvent& e) override {
        rightClick = e.mods.isPopupMenu();
        if (rightClick)
            for (int i = 0; i < pads.size(); ++i) if (e.eventComponent == pads[i]) slotMenu(i);
    }

    void refresh(int i) {
        const auto& path = slots[i]->path;
        auto* b = pads[i];
        const auto& custom = slots[i]->name;
        b->setButtonText(custom.isNotEmpty() ? custom
                         : path.isEmpty() ? String(i % NS + 1) : File(path).getFileNameWithoutExtension());
        b->setColour(TextButton::buttonColourId, i == current ? Colour(0xffe8333f) : Colour(0xff2b3138));
        b->setColour(TextButton::textColourOffId, Colours::white);
    }

    void prepareToPlay(int n, double r) override {
        const ScopedLock l(lock);
        block = n; rate = r; inter.calloc((size_t) n * 2);
        collector.reset(r);
        reverbFx.setSampleRate(r);
        echo.setSize(2, (int) (r * 0.35)); echo.clear(); echoPos = 0;     // delay 350 ms
        for (auto* s : slots) {
            if (s->sf) tsf_set_output(s->sf, TSF_STEREO_INTERLEAVED, (int) r, 0);
            if (s->vst) { s->vst->prepareToPlay(r, n); s->needExpr = true; }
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
            if (s.needExpr.exchange(false) && s.swam)
                midi.addEvent(MidiMessage::controllerEvent(1, 11, expr.load()), 0);
            s.vst->processBlock(b, midi);
            for (int c = 0; c < out.getNumChannels(); ++c) out.copyFrom(c, info_.startSample, b, c & 1, 0, n);
        }
        applyFx(s, out, info_.startSample, n);
        out.applyGain(info_.startSample, n, gain);
    }

    void applyFx(Slot& s, AudioBuffer<float>& out, int start, int n) {
        const float d = s.delay, r = s.reverb;
        const int len = echo.getNumSamples(), chans = jmin(2, out.getNumChannels());
        if (len == 0 || chans == 0) return;
        for (int i = 0; i < n; ++i) {
            for (int c = 0; c < chans; ++c) {
                const float dry = out.getSample(c, start + i), wet = echo.getSample(c, echoPos);
                echo.setSample(c, echoPos, dry + wet * 0.4f);
                out.setSample(c, start + i, dry + wet * d);
            }
            echoPos = (echoPos + 1) % len;
        }
        juce::Reverb::Parameters p;
        p.roomSize = 0.7f; p.wetLevel = r * 0.4f; p.dryLevel = 0.5f;   // dryLevel 0.5 = volume asli
        reverbFx.setParameters(p);
        if (chans > 1) reverbFx.processStereo(out.getWritePointer(0, start), out.getWritePointer(1, start), n);
        else reverbFx.processMono(out.getWritePointer(0, start), n);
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
        panel(g, { 14, 66, 230, 100 }, "MIDI LEARN");
        panel(g, { 14, 174, 76, 254 }, "PITCH");
        panel(g, { 92, 174, 76, 254 }, "MOD");
        panel(g, { 170, 174, 74, 254 }, "FADER");
        for (int b = 0; b < NB; ++b) {
            panel(g, { 254 + b * 162, 110, 156, 318 }, bankNames[b]);
            g.setColour(b == current / NS ? Colours::lime : Colour(0xff4a1018));
            g.fillEllipse(264.0f + b * 162, 119.0f, 9.0f, 9.0f);
        }
    }

    void resized() override {
        learn.setBounds(24, 96, 100, 30); clear.setBounds(134, 96, 100, 30); info.setBounds(20, 130, 218, 28);
        bend.setBounds(30, 208, 44, 206); mod.setBounds(108, 208, 44, 206); fader.setBounds(185, 208, 44, 206);
        const int centre = 254 + (NB * 162 - 6) / 2;           // tengah panel bank
        prev.setBounds(centre - 70, 68, 44, 34); next.setBounds(centre + 26, 68, 44, 34);
        audioBtn.setBounds(69, 28, 120, 28);          // tengah, di atas MIDI LEARN
        for (int i = 0; i < pads.size(); ++i) pads[i]->setBounds(264 + (i / NS) * 162, 146 + (i % NS) * 68, 136, 60);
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
        void closeButtonPressed() override { setVisible(false); JUCEApplication::getInstance()->systemRequestedQuit(); }
    };
    std::unique_ptr<Window> window;
    const String getApplicationName() override { return "V Instrument"; }
    const String getApplicationVersion() override { return "1.0"; }
    void initialise(const String&) override { window = std::make_unique<Window>(); }
    void shutdown() override { window = nullptr; }
};
START_JUCE_APPLICATION(App)
