// V Instrument - bank memori instrumen (SF2 / VST3) bergaya stage keyboard
#include <juce_audio_utils/juce_audio_utils.h>
#define TSF_IMPLEMENTATION
#include <tsf.h>
using namespace juce;

constexpr int NP = 16, tFader = 0, tPad = 1, NT = tPad + NP;

static Image makeIcon(int s) {
    Image im(Image::ARGB, s, s, true); Graphics g(im);
    g.setColour(Colour(0xffc4122f)); g.fillRoundedRectangle(0, 0, (float) s, (float) s, s * 0.18f);
    g.setColour(Colours::white); g.setFont(Font(s * 0.82f, Font::bold));
    g.drawText("V", 0, 0, s, s, Justification::centred);
    return im;
}

struct Slot {
    String path;
    std::unique_ptr<AudioPluginInstance> vst;
    tsf* sf = nullptr;
    Colour colour;                      // transparan = tanpa warna
    ~Slot() { if (sf) tsf_close(sf); }
    bool loaded() const { return sf != nullptr || vst != nullptr; }
};

struct WheelLook : LookAndFeel_V4 {
    int getSliderThumbRadius(Slider&) override { return 24; }
    void drawLinearSlider(Graphics& g, int, int y, int, int h, float pos, float, float,
                          Slider::SliderStyle, Slider& s) override {
        const auto area = s.getLocalBounds().toFloat().reduced(1);
        const float cx = area.getCentreX();
        if (s.getName() == "fader") {
            g.setColour(Colour(0xff8b9096));
            for (int i = 0; i <= 10; ++i) {
                const float t = (float) y + (float) h * (float) i / 10.0f;
                g.fillRect(cx - 19, t, 11.0f, 1.0f); g.fillRect(cx + 8, t, 11.0f, 1.0f);
            }
            g.setColour(Colours::black);
            g.fillRoundedRectangle(cx - 3, area.getY() + 10, 6, area.getHeight() - 20, 3);
            Rectangle<float> cap(cx - 17, pos - 14, 34, 28);
            g.setGradientFill(ColourGradient(Colour(0xff55595f), cx, cap.getY(), Colour(0xff0b0c0d), cx, cap.getBottom(), false));
            g.fillRoundedRectangle(cap, 4);
            g.setColour(Colour(0xff6c7178)); g.drawRoundedRectangle(cap, 4, 1);
            g.setColour(Colour(0xffe8e8e8)); g.fillRect(cx - 14, pos - 1, 28.0f, 2.0f);
            return;
        }
        g.setColour(Colour(0xff030304)); g.fillRoundedRectangle(area, 20);      // lubang roda
        g.setColour(Colour(0xff4a4e54)); g.drawRoundedRectangle(area, 20, 1);
        const auto wheel = area.reduced(6);
        ColourGradient body(Colour(0xff08090a), wheel.getX(), 0, Colour(0xff0b0c0d), wheel.getRight(), 0, false);
        body.addColour(0.38, Colour(0xff4b4f55));
        g.setGradientFill(body); g.fillRoundedRectangle(wheel, 17);
        Rectangle<float> dimple(cx - 14, pos - 14, 28, 28);                    // cekungan jempol
        g.setGradientFill(ColourGradient(Colour(0xff050506), cx, dimple.getY(), Colour(0xff666b72), cx, dimple.getBottom(), false));
        g.fillEllipse(dimple);
        g.setColour(Colour(0xff7b8087)); g.drawEllipse(dimple, 1);
    }
};

struct PadButton : TextButton {
    Colour glow;
    bool selected = false;
    void paintButton(Graphics& g, bool over, bool down) override {
        if (glow.isTransparent()) { TextButton::paintButton(g, over, down); return; }
        const auto r = getLocalBounds().toFloat().reduced(2);
        g.setColour(down ? glow.darker(0.3f) : over ? glow.brighter(0.1f) : glow);
        g.fillRoundedRectangle(r, 7);
        const auto c = r.getCentre().translated(0, -8);
        g.setGradientFill(ColourGradient(Colours::white.withAlpha(0.75f), c.x, c.y,
                                         Colours::white.withAlpha(0.0f), c.x + 34, c.y, true));
        g.fillEllipse(Rectangle<float>(68, 68).withCentre(c));
        g.setColour(Colours::white); g.fillEllipse(Rectangle<float>(12, 12).withCentre(c));
        if (selected) g.drawRoundedRectangle(r.reduced(1), 7, 3);
        const auto label = r.reduced(6, 4).removeFromBottom(18);
        g.setColour(Colours::black.withAlpha(0.45f)); g.fillRoundedRectangle(label, 4);
        g.setColour(Colours::white); g.setFont(Font(13.0f, Font::bold));
        g.drawFittedText(getButtonText(), label.toNearestInt(), Justification::centred, 1);
    }
};

struct PadEditor : Component {
    OwnedArray<TextButton> items;
    PadEditor(std::function<void(Colour)> pick, std::function<void()> change) {
        for (uint32 argb : { 0xffe53935u, 0xfffb8c00u, 0xfffdd835u, 0xff43a047u,
                             0xff00acc1u, 0xff1e88e5u, 0xff8e24aau, 0xffd81b60u }) {
            const Colour c(argb);
            add({}, [pick, c] { pick(c); })->setColour(TextButton::buttonColourId, c);
        }
        add("TANPA WARNA", [pick] { pick(Colour()); });
        add("GANTI INSTRUMEN", change);
        setSize(216, 174);
        for (int i = 0; i < 8; ++i) items[i]->setBounds(8 + (i % 4) * 51, 8 + (i / 4) * 45, 47, 40);
        items[8]->setBounds(8, 102, 200, 28); items[9]->setBounds(8, 138, 200, 28);
    }
    TextButton* add(const String& text, std::function<void()> action) {
        auto* b = items.add(new TextButton(text));
        b->onClick = [this, action] {
            action();
            if (auto* box = findParentComponentOfClass<CallOutBox>()) box->dismiss();
        };
        addAndMakeVisible(b);
        return b;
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
    TextButton learn { "LEARN" }, clear { "CLEAR" }, audioBtn { "AUDIO / MIDI" };
    OwnedArray<PadButton> pads;
    Label info;
    VST3PluginFormat vst3;
    std::unique_ptr<FileChooser> chooser;
    ApplicationProperties props;
    std::atomic<float> modValue { 0.0f }, bendValue { 0.0f };
    double rate = 44100, lfo = 0; int block = 512;
    HeapBlock<float> inter;

    MainComp() {
        PropertiesFile::Options o; o.applicationName = "V Instrument"; o.filenameSuffix = "settings";
        o.folderName = "V Instrument"; o.osxLibrarySubFolder = "Application Support";
        props.setStorageParameters(o);
        auto* p = props.getUserSettings();
        for (int i = 0; i < NT; ++i) map[i] = p->getIntValue("padmap" + String(i), -1);

        for (int i = 0; i < NP; ++i) {
            auto* s = slots.add(new Slot()); s->path = p->getValue("slot" + String(i));
            auto* b = pads.add(new PadButton()); addAndMakeVisible(b);
            s->colour = Colour::fromString(p->getValue("colour" + String(i)));
            b->setTriggeredOnMouseDown(false);
            b->addMouseListener(this, false);
            b->onClick = [this, i] { if (rightClick) return; if (learning) arm(tPad + i); else select(i, true); };
        }
        auto setup = [this](Slider& s, const String& name, double lo, double hi, double v) {
            s.setName(name); s.setSliderStyle(Slider::LinearVertical);
            s.setTextBoxStyle(Slider::NoTextBox, true, 0, 0);
            s.setRange(lo, hi); s.setValue(v, dontSendNotification);
            s.setLookAndFeel(&look); addAndMakeVisible(s);
        };
        setup(bend, "bend", -1, 1, 0); setup(mod, "mod", 0, 127, 0);
        setup(fader, "fader", 0, 1, p->getDoubleValue("expression", 1.0));
        bend.onValueChange = [this] { send(MidiMessage::pitchWheel(1, jlimit(0, 16383, 8192 + roundToInt(bend.getValue() * 8192)))); };
        bend.onDragEnd = [this] { bend.setValue(0); };
        mod.onValueChange = [this] { send(MidiMessage::controllerEvent(1, 1, roundToInt(mod.getValue()))); };
        fader.onValueChange = [this] { if (learning) arm(tFader); sendExpression(); };

        learn.setClickingTogglesState(true);
        learn.setColour(TextButton::buttonOnColourId, Colours::orange);
        learn.onClick = [this] {
            learning = learn.getToggleState(); learnTarget = -1;
            info.setText(learning ? "Klik tujuan..." : "", dontSendNotification);
            refreshAll();
        };
        clear.onClick = [this] { { const ScopedLock l(mapLock); for (int& m : map) m = -1; } info.setText("Mapping dihapus", dontSendNotification); refreshAll(); };
        audioBtn.onClick = [this] {
            auto* sel = new AudioDeviceSelectorComponent(deviceManager, 0, 0, 2, 2, true, false, true, false);
            sel->setSize(500, 450);
            DialogWindow::LaunchOptions d; d.content.setOwned(sel); d.dialogTitle = "Audio / MIDI";
            d.launchAsync();
        };
        for (Component* c : { (Component*) &learn, (Component*) &clear,
                              (Component*) &audioBtn, (Component*) &info, (Component*) &piano })
            addAndMakeVisible(c);
        info.setJustificationType(Justification::centred);
        info.setFont(Font(12.0f));
        piano.setAvailableRange(36, 101);          // 66 key: C2 - F7
        piano.setScrollButtonsVisible(false);

        setSize(1400, 640);
        auto xml = p->getXmlValue("audio");
        setAudioChannels(0, 2, xml.get());
        useFocusrite();
        for (auto& d : MidiInput::getAvailableDevices()) deviceManager.setMidiInputDeviceEnabled(d.identifier, true);
        deviceManager.addMidiInputDeviceCallback({}, this);
        current = jlimit(0, NP - 1, p->getIntValue("current", 0));
        for (int i = 0; i < NP; ++i) refresh(i);
        select(current, false);
       #if JUCE_WINDOWS
        const auto link = File::getSpecialLocation(File::userDesktopDirectory).getChildFile("V Instrument.lnk");
        if (!link.existsAsFile())
            File::getSpecialLocation(File::currentExecutableFile).createShortcut("V Instrument", link);
       #endif
    }

    ~MainComp() override {
        deviceManager.removeMidiInputDeviceCallback({}, this);
        auto* p = props.getUserSettings();
        if (auto x = deviceManager.createStateXml()) p->setValue("audio", x.get());
        for (int i = 0; i < NT; ++i) p->setValue("padmap" + String(i), map[i]);
        for (int i = 0; i < slots.size(); ++i) {
            p->setValue("slot" + String(i), slots[i]->path);
            p->setValue("colour" + String(i), slots[i]->colour.toString());
        }
        p->setValue("current", current); p->setValue("expression", fader.getValue());
        p->saveIfNeeded();
        shutdownAudio();
        for (auto* s : { &bend, &mod, &fader }) s->setLookAndFeel(nullptr);
    }

    // Pakai Focusrite (ASIO) setiap aplikasi dibuka, kalau driver-nya ada
    void useFocusrite() {
        for (auto* type : deviceManager.getAvailableDeviceTypes()) {
            if (type->getTypeName() != "ASIO") continue;
            type->scanForDevices();
            const auto names = type->getDeviceNames();
            String chosen;
            for (auto& n : names) if (n.containsIgnoreCase("Focusrite USB")) chosen = n;
            if (chosen.isEmpty())
                for (auto& n : names) if (n.containsIgnoreCase("Focusrite")) chosen = n;
            if (chosen.isEmpty()) return;
            deviceManager.setCurrentAudioDeviceType("ASIO", true);
            auto setup = deviceManager.getAudioDeviceSetup();
            setup.inputDeviceName = setup.outputDeviceName = chosen;
            setup.useDefaultOutputChannels = true;
            const auto error = deviceManager.setAudioDeviceSetup(setup, true);
            if (error.isNotEmpty()) info.setText("Focusrite gagal dibuka", dontSendNotification);
            return;
        }
    }

    void sendExpression() { send(MidiMessage::controllerEvent(1, 11, roundToInt(fader.getValue() * 127.0))); }

    void send(MidiMessage m) { m.setTimeStamp(Time::getMillisecondCounterHiRes() * 0.001); apply(m); collector.addMessageToQueue(m); }
    void apply(const MidiMessage& m) {
        if (m.isPitchWheel()) bendValue = (m.getPitchWheelValue() - 8192) / 8192.0f;
        if (m.isControllerOfType(1)) modValue = m.getControllerValue() / 127.0f;
    }

    void arm(int target) {
        learnTarget = target;
        info.setText("Gerakkan kontrol MIDI...", dontSendNotification);
        refreshAll();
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
                MessageManager::callAsync([self] { if (self) { self->info.setText("Tersimpan. Klik tujuan lain.", dontSendNotification); self->refreshAll(); } });
                return;
            }
            for (int t = 0; t < NT; ++t)
                if (map[t] == code) {
                    const int value = m.isController() ? m.getControllerValue() : 0;
                    if (press || t == tFader)
                        MessageManager::callAsync([self, t, value] {
                            if (!self) return;
                            if (t == tFader) self->fader.setValue(value / 127.0);
                            else self->select(t - tPad, false);
                        });
                    return;                     // kontrol yang dipetakan tidak ikut berbunyi
                }
        }
        apply(m); collector.addMessageToQueue(m);
        if (m.isControllerOfType(11))
            MessageManager::callAsync([self, v = m.getControllerValue()] {
                if (self) self->fader.setValue(v / 127.0, dontSendNotification);
            });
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
        if (s.loaded()) { sendExpression(); return; }
        if (s.path.isNotEmpty()) load(i, File(s.path));
        else if (mayBrowse) browse(i);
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
        {
            const ScopedLock l(lock);
            auto& s = *slots[i];
            if (s.sf) tsf_close(s.sf);
            s.sf = sf; s.vst = std::move(vst); s.path = file.getFullPathName();
        }
        refresh(i);
        sendExpression();
    }

    void mouseDown(const MouseEvent& e) override {
        rightClick = e.mods.isPopupMenu();
        if (rightClick)
            for (int i = 0; i < pads.size(); ++i) if (e.eventComponent == pads[i]) editPad(i);
    }

    void editPad(int i) {
        auto panel = std::make_unique<PadEditor>(
            [this, i](Colour c) { slots[i]->colour = c; refresh(i); },
            [this, i] { browse(i); });
        CallOutBox::launchAsynchronously(std::move(panel), pads[i]->getBounds(), this);
    }

    void refreshAll() { for (int i = 0; i < pads.size(); ++i) refresh(i); }

    void refresh(int i) {
        const auto& path = slots[i]->path;
        auto* b = pads[i];
        String text = path.isEmpty() ? "PAD " + String(i + 1) : File(path).getFileNameWithoutExtension();
        Colour colour(i == current ? 0xffe8333f : 0xff2b3138);
        if (learning) {
            const ScopedLock l(mapLock);
            const int code = map[tPad + i];
            text << "\n" << (code < 0 ? String("MIDI: -")
                             : code >= 1000 ? "Note " + MidiMessage::getMidiNoteName(code - 1000, true, true, 3)
                                            : "CC " + String(code));
            if (learnTarget == tPad + i) colour = Colour(0xffe08a00);
            else if (code >= 0) colour = Colour(0xff1f7a5c);
        }
        b->setButtonText(text);
        b->glow = learning ? Colour() : slots[i]->colour;
        b->selected = i == current;
        b->setColour(TextButton::buttonColourId, colour);
        b->setColour(TextButton::textColourOffId, Colours::white);
        b->repaint();
    }

    // Seret satu pad ke pad lain untuk bertukar posisi (mapping MIDI tetap di posisi pad)
    void mouseUp(const MouseEvent& e) override {
        if (learning || e.mods.isPopupMenu() || e.getDistanceFromDragStart() < 10) return;
        int from = -1, to = -1;
        const auto point = e.getEventRelativeTo(this).getPosition();
        for (int i = 0; i < pads.size(); ++i) {
            if (e.eventComponent == pads[i]) from = i;
            if (pads[i]->getBounds().contains(point)) to = i;
        }
        if (from < 0 || to < 0 || from == to) return;
        {
            const ScopedLock l(lock);
            slots.swap(from, to);
            if (current == from) current = to;
            else if (current == to) current = from;
        }
        refreshAll();
    }

    void prepareToPlay(int n, double r) override {
        const ScopedLock l(lock);
        block = n; rate = r; inter.calloc((size_t) n * 2);
        collector.reset(r);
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
        Rectangle<float> plate(14, 174, 230, 254);                             // alas pitch, mod, fader
        g.setGradientFill(ColourGradient(Colour(0xff2c2e32), 14, 174, Colour(0xff121315), 14, 428, false));
        g.fillRoundedRectangle(plate, 10);
        g.setColour(Colours::white); g.setFont(Font(11.0f, Font::bold));
        g.drawText("PITCH", 23, 400, 60, 18, Justification::centred);
        g.drawText("MODULATION", 83, 400, 80, 18, Justification::centred);
        g.drawText("EXPRESSION", 165, 400, 80, 18, Justification::centred);
    }

    void resized() override {
        learn.setBounds(24, 96, 100, 30); clear.setBounds(134, 96, 100, 30); info.setBounds(20, 130, 218, 28);
        bend.setBounds(27, 188, 52, 208); mod.setBounds(97, 188, 52, 208); fader.setBounds(183, 188, 44, 208);
        audioBtn.setBounds(69, 28, 120, 28);      // tengah, di atas MIDI LEARN
        for (int i = 0; i < pads.size(); ++i) pads[i]->setBounds(254 + (i % 4) * 286, 66 + (i / 4) * 93, 274, 83);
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
