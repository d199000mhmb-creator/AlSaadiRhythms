#include <juce_audio_utils/juce_audio_utils.h>
using namespace juce;
static String ar(const char* s) { return String::fromUTF8(s); }
static File libraryRoot() {
    auto f = File::getSpecialLocation(File::userApplicationDataDirectory).getChildFile("AlSaadiRhythms");
    f.createDirectory(); return f;
}
static File beatsFile(const File& f) { return f.getSiblingFile(f.getFileName() + ".beats"); }

struct Loop {
    AudioBuffer<float> audio; double sr = 44100, beats = 4; Array<int> slices;
    int len() const { return audio.getNumSamples(); }
    int end(int k) const { return k + 1 < slices.size() ? slices[k + 1] : len(); }
    double beatOf(int k) const { return beats * slices[k] / len(); }
    void detect() { // تقطيع الإيقاع عند بداية كل ضربة
        slices = { 0 };
        const int hop = jmax(1, int(sr * 0.005)), gap = int(sr * 0.06);
        float avg = 0, peak = audio.getMagnitude(0, len());
        for (int p = 0; p + hop <= len(); p += hop) {
            float e = audio.getMagnitude(p, hop);
            if (e > peak * 0.08f && e > avg * 1.8f && p - slices.getLast() > gap && slices.size() < 92) slices.add(p);
            avg = avg * 0.7f + e * 0.3f;
        }
    }
    bool saveMidi(const File& f, double speed) const {
        MidiMessageSequence s;
        for (int k = 0; k < slices.size(); ++k) {
            double on = beatOf(k) / speed * 960, off = beats * end(k) / len() / speed * 960;
            float vel = jlimit(0.2f, 1.0f, audio.getMagnitude(slices[k], end(k) - slices[k]));
            s.addEvent(MidiMessage::noteOn(1, 36 + k, vel), on);
            s.addEvent(MidiMessage::noteOff(1, 36 + k), jmax(on + 1, off - 1));
        }
        MidiFile m; m.setTicksPerQuarterNote(960); m.addTrack(s);
        f.deleteFile(); FileOutputStream out(f);
        return out.openedOk() && m.writeTo(out);
    }
};

class Proc : public AudioProcessor {
public:
    Proc() : AudioProcessor(BusesProperties().withOutput("Out", AudioChannelSet::stereo(), true)) { formats.registerBasicFormats(); }
    AudioFormatManager formats;
    std::atomic<bool> playing { false };
    std::atomic<float> volume { 0.8f }, speed { 1.0f };
    File current;
    // EQ منخفض/وسط/عالي، فلترين، فلانجر (مقدار/سرعة)، صدى، ريفيرب، تشويه، موازنة
    std::atomic<float> fx[11] { 0.f, 0.f, 0.f, 20000.f, 20.f, 0.f, 0.3f, 0.f, 0.f, 0.f, 0.f };
    String parts[8]; int part = 0; StringArray favs;
    std::shared_ptr<Loop> getLoop() { const SpinLock::ScopedLockType l(lock); return loop; }

    void load(const File& f) {
        std::unique_ptr<AudioFormatReader> r(formats.createReaderFor(f));
        if (!r || r->lengthInSamples < 64 || r->lengthInSamples > r->sampleRate * 120) return;
        auto n = std::make_shared<Loop>();
        n->sr = r->sampleRate;
        n->audio.setSize(2, int(r->lengthInSamples));
        r->read(&n->audio, 0, n->len(), 0, true, true);
        n->beats = beatsFile(f).loadFileAsString().getDoubleValue();
        if (n->beats <= 0) { // تخمين: أقرب طول إلى 100 BPM
            double secs = n->len() / n->sr, best = 1e9;
            for (double b : { 1., 2., 4., 8., 16., 32., 64. }) {
                double d = std::abs(std::log(b * 60 / secs / 100));
                if (d < best) { best = d; n->beats = b; }
            }
        }
        n->detect();
        std::shared_ptr<Loop> old; // يُحذف القديم خارج خيط الصوت
        { const SpinLock::ScopedLockType l(lock); old = loop; loop = n; for (auto& v : voices) v.slice = -1; }
        current = f;
    }
    void unload() { const SpinLock::ScopedLockType l(lock); loop.reset(); current = File(); }
    void setBeats(double b) {
        if (b <= 0 || !current.existsAsFile()) return;
        beatsFile(current).replaceWithText(String(b)); load(current);
    }

    void processBlock(AudioBuffer<float>& out, MidiBuffer& midi) override {
        out.clear();
        const SpinLock::ScopedTryLockType l(lock);
        if (!l.isLocked() || loop == nullptr) return;
        auto& a = *loop;
        double bpm = 0, ppq = 0; bool host = false;
        if (auto* h = getPlayHead())
            if (auto pos = h->getPosition()) {
                bpm = pos->getBpm().orFallback(0.0);
                ppq = pos->getPpqPosition().orFallback(0.0);
                host = pos->getIsPlaying();
            }
        if (bpm <= 0) bpm = a.beats * 60.0 * a.sr / a.len();
        const double sp = speed, step = bpm * sp / 60.0 / getSampleRate();
        const bool on = playing;
        if (!on) freeBeat = 0;
        auto it = midi.cbegin();
        for (int i = 0; i < out.getNumSamples(); ++i) {
            for (; it != midi.cend() && (*it).samplePosition <= i; ++it) {
                auto m = (*it).getMessage();
                int k = m.getNoteNumber() - 36;
                if (m.isNoteOn() && k >= 0 && k < a.slices.size()) {
                    voices[nextVoice] = { k, (double) a.slices[k], m.getFloatVelocity() > 0 ? 1.0f : 0.0f };
                    nextVoice = (nextVoice + 1) % 16;
                }
            }
            if (on) {
                double beat = std::fmod(jmax(0.0, host ? ppq * sp + i * step : freeBeat), a.beats);
                int k = a.slices.size() - 1;
                while (k > 0 && a.beatOf(k) > beat) --k;
                double pos = a.slices[k] + (beat - a.beatOf(k)) * 60.0 / (bpm * sp) * a.sr;
                // تلاشي قصير عند أطراف الشريحة لمنع الطقطقة
                double nextBeat = k + 1 < a.slices.size() ? a.beatOf(k + 1) : a.beats;
                double left = jmin((a.end(k) - pos) / a.sr, (nextBeat - beat) * 60.0 / (bpm * sp));
                if (pos < a.end(k)) add(out, i, a, pos, (float) jlimit(0.0, 1.0, left / 0.003));
                freeBeat += step;
            }
            for (auto& v : voices) {
                if (v.slice < 0) continue;
                add(out, i, a, v.pos, v.gain * (float) jlimit(0.0, 1.0, (a.end(v.slice) - v.pos) / (a.sr * 0.003)));
                v.pos += a.sr / getSampleRate();
                if (v.pos >= a.end(v.slice)) v.slice = -1;
            }
        }
        applyFx(out, bpm);
        out.applyGain(volume);
    }

    void getStateInformation(MemoryBlock& d) override {
        XmlElement x("s");
        x.setAttribute("file", current.getFullPathName()); x.setAttribute("vol", (double) volume);
        x.setAttribute("speed", (double) speed); x.setAttribute("play", (bool) playing);
        for (int i = 0; i < 11; ++i) x.setAttribute("fx" + String(i), (double) fx[i]);
        for (int i = 0; i < 8; ++i) x.setAttribute("part" + String(i), parts[i]);
        x.setAttribute("part", part);
        copyXmlToBinary(x, d);
    }
    void setStateInformation(const void* d, int n) override {
        if (auto x = getXmlFromBinary(d, n)) {
            volume = (float) x->getDoubleAttribute("vol", 0.8); speed = (float) x->getDoubleAttribute("speed", 1.0);
            playing = x->getBoolAttribute("play");
            for (int i = 0; i < 11; ++i) fx[i] = (float) x->getDoubleAttribute("fx" + String(i), fx[i]);
            for (int i = 0; i < 8; ++i) parts[i] = x->getStringAttribute("part" + String(i));
            part = jlimit(0, 7, x->getIntAttribute("part"));
            auto path = x->getStringAttribute("file");
            if (File::isAbsolutePath(path) && File(path).existsAsFile()) load(File(path));
        }
    }
    const String getName() const override { return "AlSaadi Rhythms"; }
    void prepareToPlay(double sr, int) override {
        for (auto& c : filt) for (auto& f : c) f.reset();
        for (int c = 0; c < 2; ++c) { fl[c].assign((size_t) (sr * 0.02) + 4, 0.f); dl[c].assign((size_t) (sr * 2.0) + 4, 0.f); }
        fp = dp = 0; phase = 0; verb.setSampleRate(sr); verb.reset();
    }
    void releaseResources() override {}
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const String getProgramName(int) override { return {}; }
    void changeProgramName(int, const String&) override {}
    bool hasEditor() const override { return true; }
    AudioProcessorEditor* createEditor() override;
private:
    struct Voice { int slice = -1; double pos = 0; float gain = 1; };
    Voice voices[16]; int nextVoice = 0; double freeBeat = 0;
    SpinLock lock; std::shared_ptr<Loop> loop;
    IIRFilter filt[2][5]; Reverb verb; std::vector<float> fl[2], dl[2]; int fp = 0, dp = 0; double phase = 0;
    void applyFx(AudioBuffer<float>& out, double bpm) {
        const double sr = getSampleRate(); const int n = out.getNumSamples();
        if (out.getNumChannels() < 2 || fl[0].empty()) return;
        auto gain = [this](int i) { return Decibels::decibelsToGain((float) fx[i]); };
        for (int c = 0; c < 2; ++c) {
            filt[c][0].setCoefficients(IIRCoefficients::makeLowShelf(sr, 200, 0.7, gain(0)));
            filt[c][1].setCoefficients(IIRCoefficients::makePeakFilter(sr, 1000, 0.8, gain(1)));
            filt[c][2].setCoefficients(IIRCoefficients::makeHighShelf(sr, 5000, 0.7, gain(2)));
            filt[c][3].setCoefficients(IIRCoefficients::makeLowPass(sr, jmin((double) fx[3], sr * 0.45)));
            filt[c][4].setCoefficients(IIRCoefficients::makeHighPass(sr, (double) fx[4]));
            for (auto& f : filt[c]) f.processSamples(out.getWritePointer(c), n);
        }
        const float flMix = fx[5], rate = fx[6], echo = fx[7], drive = fx[9], pan = fx[10];
        const int flN = (int) fl[0].size(), dlN = (int) dl[0].size();
        const int dt = jlimit(1, dlN - 1, (int) (sr * 45.0 / jmax(20.0, bpm))); // صدى 3/16
        for (int i = 0; i < n; ++i) {
            const double d = sr * (0.001 + 0.003 * (1.0 + std::sin(phase)));
            phase = std::fmod(phase + MathConstants<double>::twoPi * rate / sr, MathConstants<double>::twoPi);
            double rp = fp - d; if (rp < 0) rp += flN;
            const int a = (int) rp % flN; const float t = float(rp - std::floor(rp));
            for (int c = 0; c < 2; ++c) {
                float x = out.getSample(c, i);
                if (drive > 0) x += drive * (std::tanh(x * 6.0f) * 0.6f - x);
                const float w = fl[c][(size_t) a] * (1 - t) + fl[c][(size_t) ((a + 1) % flN)] * t;
                fl[c][(size_t) fp] = x + w * 0.5f * flMix;
                x += w * flMix;
                const float e = dl[c][(size_t) ((dp - dt + dlN) % dlN)];
                dl[c][(size_t) dp] = x + e * 0.35f;
                x += e * echo;
                out.setSample(c, i, x * jmin(1.0f, c == 0 ? 1.0f - pan : 1.0f + pan));
            }
            fp = (fp + 1) % flN; dp = (dp + 1) % dlN;
        }
        if (fx[8] > 0) {
            Reverb::Parameters r; r.wetLevel = fx[8] * 0.5f; r.dryLevel = 1.0f - fx[8] * 0.3f;
            verb.setParameters(r); verb.processStereo(out.getWritePointer(0), out.getWritePointer(1), n);
        }
    }
    static void add(AudioBuffer<float>& out, int i, const Loop& a, double pos, float g) {
        int p = (int) pos;
        if (p < 0 || p >= a.len() - 1) return;
        float f = float(pos - p);
        for (int c = 0; c < out.getNumChannels(); ++c) {
            auto* s = a.audio.getReadPointer(jmin(c, 1));
            out.addSample(c, i, g * (s[p] + f * (s[p + 1] - s[p])));
        }
    }
};

static Font fnt(float h) { return Font(FontOptions(h)); }
struct Box : ListBox {
    void paintOverChildren(Graphics& g) override {
        if (getListBoxModel()->getNumRows() > 0 || getHeight() < 200) return;
        g.setColour(Colour(0xffb9b2f0)); g.setFont(fnt(34));
        g.drawText(ar("المكتبة فارغة"), 0, getHeight() / 2 - 40, getWidth(), 44, Justification::centred);
        g.drawText(ar("أضف إيقاعاتك"), 0, getHeight() / 2 + 8, getWidth(), 44, Justification::centred);
    }
};
struct List : ListBoxModel {
    Box box; Array<File> items; std::function<void(File)> onPick;
    List() { box.setModel(this); box.setRowHeight(48); }
    void set(Array<File> a) { items = a; box.deselectAllRows(); box.updateContent(); box.repaint(); }
    File selected() const { return items[box.getSelectedRow()]; }
    int getNumRows() override { return items.size(); }
    void paintListBoxItem(int row, Graphics& g, int w, int h, bool sel) override {
        if (sel) g.fillAll(Colour(0xff3b2f9e));
        auto f = items[row];
        g.setColour(Colours::white); g.setFont(fnt(26));
        g.drawText(f.isDirectory() ? f.getFileName() : f.getFileNameWithoutExtension(), 12, 0, w - 24, h, Justification::centredRight);
    }
    void selectedRowsChanged(int row) override { if (row >= 0 && onPick) onPick(items[row]); }
};
struct Look : LookAndFeel_V4 {
    Look() {
        setColour(ListBox::backgroundColourId, Colour(0xff0b0c28));
        setColour(TextButton::buttonColourId, Colour(0xff342c6e));
        setColour(TextButton::buttonOnColourId, Colour(0xff1565e0));
        setColour(ComboBox::backgroundColourId, Colour(0xff0b0c28));
        setColour(Slider::rotarySliderFillColourId, Colour(0xff2f9bff));
        setColour(Slider::thumbColourId, Colour(0xffc9c2ff));
        setColour(Slider::trackColourId, Colour(0xff1e88ff));
    }
    Font getTextButtonFont(TextButton&, int) override { return fnt(26); }
    Font getComboBoxFont(ComboBox&) override { return fnt(26); }
    Font getPopupMenuFont() override { return fnt(24); }
};
struct Canvas : Component {
    std::function<void(Graphics&)> painter;
    void paint(Graphics& g) override { painter(g); }
};

struct DragMidi : TextButton {
    std::function<void()> onDrag; bool started = false;
    void mouseDown(const MouseEvent&) override { started = false; }
    void mouseDrag(const MouseEvent& e) override {
        if (!started && e.getDistanceFromDragStart() > 5) { started = true; onDrag(); }
    }
};

class Editor : public AudioProcessorEditor {
public:
    Editor(Proc& pr) : AudioProcessorEditor(pr), p(pr) {
        setLookAndFeel(&look);
        addAndMakeVisible(ui);
        ui.painter = [this](Graphics& g) { draw(g); };
        auto put = [this](Component& c, int x, int y, int w, int h, int page) {
            ui.addAndMakeVisible(c); c.setBounds(x, y, w, h); if (page >= 0) pages[page].add(&c); };
        auto btn = [&](TextButton& b, const char* t, int x, int y, int w, int h, int page) {
            b.setButtonText(ar(t)); put(b, x, y, w, h, page); };
        btn(tabs[0], "المتصفح", 1140 - 240, 122, 240, 60, -1);
        btn(tabs[1], "المكسر", 650, 122, 240, 60, -1);
        btn(tabs[2], "الإعدادات", 400, 122, 240, 60, -1);
        for (int i = 0; i < 3; ++i) tabs[i].onClick = [this, i] { show(i); };
        // الأعمدة من اليمين: الأدوات، المجلدات، الإيقاعات
        put(combo, 1152, 276, 356, 52, 0);
        btn(half, "نصف السرعة", 1152, 340, 356, 52, 0);
        btn(dbl, "ضعف السرعة", 1152, 402, 356, 52, 0);
        btn(midi, "اسحب MIDI من هنا", 1152, 482, 356, 110, 0);
        btn(addFav, "★ إضافة للمفضلة", 1152, 660, 356, 52, 0);
        put(favList.box, 1152, 718, 356, 130, 0);
        put(folders.box, 586, 276, 530, 510, 0); put(files.box, 20, 276, 530, 510, 0);
        btn(newFolder, "+ إضافة مجموعة", 600, 212, 230, 52, 0);
        btn(import, "+ استيراد إيقاع", 34, 212, 230, 52, 0);
        btn(renFolder, "تسمية", 860, 796, 256, 52, 0); btn(delFolder, "حذف", 586, 796, 256, 52, 0);
        btn(renFile, "تسمية", 294, 796, 256, 52, 0); btn(delFile, "حذف", 20, 796, 256, 52, 0);
        const char* names[11] = { "منخفض EQ", "وسط EQ", "عالي EQ", "فلتر Low Pass", "فلتر High Pass",
                                  "فلانجر", "سرعة الفلانجر", "صدى Delay", "ريفيرب", "تشويه Drive", "يسار / يمين" };
        const double lo[11] = { -18, -18, -18, 200, 20, 0, 0.05, 0, 0, 0, -1 };
        const double hi[11] = { 18, 18, 18, 20000, 2000, 1, 5, 1, 1, 1, 1 };
        const double def[11] = { 0, 0, 0, 20000, 20, 0, 0.3, 0, 0, 0, 0 };
        for (int i = 0; i < 11; ++i) {
            auto& k = knobs[i]; const int x = 1286 - (i % 6) * 250, y = 260 + (i / 6) * 300;
            k.setSliderStyle(Slider::RotaryHorizontalVerticalDrag);
            k.setRange(lo[i], hi[i], 0.01);
            if (i == 3 || i == 4) k.setSkewFactorFromMidPoint(i == 3 ? 3000 : 250);
            k.setValue(p.fx[i], dontSendNotification);
            k.setDoubleClickReturnValue(true, def[i]);
            k.setTextBoxStyle(Slider::TextBoxBelow, false, 120, 30);
            k.onValueChange = [this, i] { p.fx[i] = (float) knobs[i].getValue(); };
            put(k, x - 20, y, 240, 220, 1);
            kl[i].setText(ar(names[i]), dontSendNotification); kl[i].setFont(fnt(28));
            kl[i].setJustificationType(Justification::centred);
            put(kl[i], x - 20, y - 44, 240, 40, 1);
        }
        btn(openLib, "فتح مجلد المكتبة", 618, 330, 300, 60, 2);
        openLib.onClick = [] { libraryRoot().revealToUser(); };
        beatsLabel.setText(ar("عدد نبضات الإيقاع الحالي:"), dontSendNotification); beatsLabel.setFont(fnt(28));
        put(beatsLabel, 768, 460, 340, 50, 2);
        beats.setEditable(true); beats.setFont(fnt(28));
        beats.setColour(Label::outlineColourId, Colours::grey);
        put(beats, 640, 460, 110, 50, 2);
        btn(play, "▶", 46, 890, 100, 96, -1); btn(stop, "■", 170, 902, 80, 76, -1);
        put(vol, 320, 930, 340, 50, -1);
        for (int i = 0; i < 8; ++i) {
            partB[i].setButtonText(String(i + 1)); put(partB[i], 730 + i * 93, 918, 74, 62, -1);
            partB[i].onClick = [this, i] {
                p.part = i; const File f(File::isAbsolutePath(p.parts[i]) ? File(p.parts[i]) : File());
                if (f.existsAsFile()) p.load(f); else p.unload();
                sync(); };
        }
        beats.onTextChange = [this] { p.setBeats(beats.getText().getDoubleValue()); sync(); };
        folders.onPick = [this](File f) { combo.setSelectedId(folders.items.indexOf(f) + 2, dontSendNotification); refreshFiles(); };
        files.onPick = favList.onPick = [this](File f) { p.load(f); p.parts[p.part] = f.getFullPathName(); sync(); };
        combo.onChange = [this] {
            const int i = combo.getSelectedId() - 2;
            if (i >= 0) folders.box.selectRow(i); else { folders.box.deselectAllRows(); refreshFiles(); } };
        addFav.onClick = [this] {
            if (!p.current.existsAsFile()) return;
            p.favs = readFavs(); p.favs.addIfNotAlreadyThere(p.current.getFullPathName()); saveFavs(); };
        newFolder.onClick = [this] { ask(ar("مجموعة جديدة"), [this](String n) {
            libraryRoot().getChildFile(n).createDirectory(); refreshFolders(); }); };
        renFolder.onClick = [this] { rename(folders.selected(), true); };
        renFile.onClick = [this] { rename(files.selected(), false); };
        delFolder.onClick = [this] { auto f = folders.selected();
            if (!f.isDirectory()) return;
            if (p.current.isAChildOf(f)) p.unload();
            f.moveToTrash(); refreshFolders(); };
        delFile.onClick = [this] { auto f = files.selected();
            if (!f.existsAsFile()) return;
            if (p.current == f) p.unload();
            beatsFile(f).moveToTrash(); f.moveToTrash(); refreshFiles(); };
        import.onClick = [this] { doImport(); };
        play.onClick = [this] { p.playing = true; sync(); };
        stop.onClick = [this] { p.playing = false; sync(); };
        half.onClick = [this] { p.speed = p.speed == 0.5f ? 1.0f : 0.5f; sync(); };
        dbl.onClick = [this] { p.speed = p.speed == 2.0f ? 1.0f : 2.0f; sync(); };
        midi.onDrag = [this] {
            auto a = p.getLoop(); if (a == nullptr) return;
            auto f = File::getSpecialLocation(File::tempDirectory)
                         .getChildFile(p.current.getFileNameWithoutExtension() + ".mid");
            if (a->saveMidi(f, p.speed))
                DragAndDropContainer::performExternalDragDropOfFiles({ f.getFullPathName() }, false, &midi);
        };
        vol.setRange(0, 1); vol.setValue(p.volume, dontSendNotification);
        vol.setTextBoxStyle(Slider::NoTextBox, true, 0, 0);
        vol.onValueChange = [this] { p.volume = (float) vol.getValue(); };
        setSize(960, 640);
        refreshFolders(); refreshFavs(); show(0); sync();
    }
    ~Editor() override { setLookAndFeel(nullptr); }
    void resized() override { ui.setBounds(0, 0, 1536, 1024); ui.setTransform(AffineTransform::scale(getWidth() / 1536.0f)); }
private:
    Proc& p; Look look; Canvas ui; List folders, files, favList; int page = 0;
    TextButton tabs[3], partB[8], newFolder, renFolder, delFolder, import, renFile, delFile, play, stop, half, dbl, addFav, openLib;
    DragMidi midi; Slider vol, knobs[11]; Label kl[11], beatsLabel, beats; ComboBox combo;
    Array<Component*> pages[3];
    std::unique_ptr<FileChooser> chooser; std::unique_ptr<AlertWindow> box;

    void show(int n) {
        page = n;
        for (int i = 0; i < 3; ++i) { for (auto* c : pages[i]) c->setVisible(i == n); tabs[i].setToggleState(i == n, dontSendNotification); }
        ui.repaint();
    }
    void panel(Graphics& g, int x, int y, int w, int h, const char* title) {
        g.setColour(Colour(0xff17153f)); g.fillRoundedRectangle((float) x, (float) y, (float) w, (float) h, 14);
        g.setGradientFill(ColourGradient(Colour(0xff3a2390), (float) x, (float) y, Colour(0xff1d1855), (float) x, y + 70.0f, false));
        g.fillRoundedRectangle((float) x, (float) y, (float) w, 68, 14);
        g.setColour(Colour(0xff6a62b8)); g.drawRoundedRectangle((float) x, (float) y, (float) w, (float) h, 14, 2);
        g.setColour(Colours::white); g.setFont(fnt(32));
        g.drawText(ar(title), x + 10, y + 10, w - 30, 50, Justification::centredRight);
    }
    void draw(Graphics& g) {
        g.fillAll(Colour(0xff201c4a));
        g.setGradientFill(ColourGradient(Colour(0xff1b1250), 0, 0, Colour(0xff6a1fc0), 768, 110, true));
        g.fillRect(0, 0, 1536, 110);
        g.setColour(Colours::white); g.setFont(fnt(48));
        g.drawText(ar("مكتبة إيقاعات محمد الساعدي"), 0, 8, 1536, 58, Justification::centred);
        g.setColour(Colour(0xff9fd0ff)); g.setFont(fnt(30));
        g.drawText("Rhythm Library", 0, 66, 1536, 36, Justification::centred);
        if (page == 0) {
            panel(g, 1140, 200, 380, 660, "المجلدات");
            panel(g, 576, 200, 550, 660, ""); panel(g, 10, 200, 550, 660, "");
            g.setColour(Colours::white); g.setFont(fnt(32));
            g.drawText(ar("المجموعات"), 850, 212, 260, 50, Justification::centredRight);
            g.drawText(ar("الإيقاعات"), 280, 212, 264, 50, Justification::centredRight);
            g.drawText(ar("المفضلة ★"), 1152, 606, 350, 44, Justification::centredRight);
        } else panel(g, 10, 200, 1516, 660, page == 1 ? "المكسر والمؤثرات" : "الإعدادات");
        g.setColour(Colour(0xff342c6e)); g.fillRoundedRectangle(14, 870, 1508, 140, 16);
        g.setColour(Colours::white); g.setFont(fnt(28));
        g.drawText(ar("مستوى الصوت الرئيسي"), 320, 885, 340, 40, Justification::centred);
        g.drawText(ar("الأجزاء"), 1300, 878, 170, 36, Justification::centredRight);
    }
    StringArray readFavs() { StringArray a; libraryRoot().getChildFile("favorites.txt").readLines(a); a.removeEmptyStrings(); return a; }
    void saveFavs() { libraryRoot().getChildFile("favorites.txt").replaceWithText(p.favs.joinIntoString("\n")); refreshFavs(); }
    void refreshFavs() {
        Array<File> a;
        for (auto& s : readFavs()) if (File::isAbsolutePath(s) && File(s).existsAsFile()) a.add(File(s));
        favList.set(a);
    }
    void sync() {
        play.setToggleState(p.playing, dontSendNotification);
        half.setToggleState(p.speed == 0.5f, dontSendNotification);
        dbl.setToggleState(p.speed == 2.0f, dontSendNotification);
        for (int i = 0; i < 8; ++i) partB[i].setToggleState(i == p.part, dontSendNotification);
        auto a = p.getLoop();
        beats.setText(a ? String(a->beats) : "-", dontSendNotification);
    }
    void refreshFolders() {
        auto a = libraryRoot().findChildFiles(File::findDirectories, false); a.sort();
        folders.set(a);
        combo.clear(dontSendNotification); combo.addItem(ar("جميع المجلدات"), 1);
        for (int i = 0; i < a.size(); ++i) combo.addItem(a[i].getFileName(), i + 2);
        combo.setSelectedId(1, dontSendNotification);
        refreshFiles();
    }
    void refreshFiles() {
        auto d = folders.selected();
        auto a = (d.isDirectory() ? d : libraryRoot()).findChildFiles(File::findFiles, true, "*.wav;*.aif;*.aiff;*.mp3;*.flac;*.ogg");
        a.sort(); files.set(a);
    }
    void ask(const String& title, std::function<void(String)> done) {
        box = std::make_unique<AlertWindow>(title, "", MessageBoxIconType::NoIcon);
        box->addTextEditor("n", "");
        box->addButton(ar("موافق"), 1, KeyPress(KeyPress::returnKey));
        box->addButton(ar("إلغاء"), 0, KeyPress(KeyPress::escapeKey));
        ui.addAndMakeVisible(*box);
        box->centreAroundComponent(&ui, box->getWidth(), box->getHeight());
        box->enterModalState(true, ModalCallbackFunction::create([this, done](int r) {
            auto n = File::createLegalFileName(box->getTextEditorContents("n").trim());
            box->setVisible(false);
            if (r == 1 && n.isNotEmpty()) done(n);
        }), false);
    }
    void rename(File f, bool folder) {
        if (!f.exists()) return;
        ask(ar("الاسم الجديد"), [this, f, folder](String n) {
            auto to = f.getSiblingFile(folder ? n : n + f.getFileExtension());
            if (to.exists()) return;
            const bool wasCurrent = p.current == f, inside = p.current.isAChildOf(f);
            auto rel = inside ? p.current.getRelativePathFrom(f) : String();
            if (!f.moveFileTo(to)) return;
            if (!folder) beatsFile(f).moveFileTo(beatsFile(to));
            if (wasCurrent) p.current = to;
            if (inside) p.current = to.getChildFile(rel);
            auto move = [&](String v) {
                if (v == f.getFullPathName()) return to.getFullPathName();
                const auto pre = f.getFullPathName() + File::getSeparatorString();
                return v.startsWith(pre) ? to.getFullPathName() + File::getSeparatorString() + v.substring(pre.length()) : v;
            };
            for (auto& v : p.parts) v = move(v);
            p.favs = readFavs(); for (auto& v : p.favs) v = move(v);
            saveFavs();
            if (folder) refreshFolders(); else refreshFiles();
        });
    }
    void doImport() {
        auto dir = folders.selected();
        if (!dir.isDirectory()) { dir = libraryRoot().getChildFile(ar("عام")); dir.createDirectory(); }
        chooser = std::make_unique<FileChooser>(ar("اختر الإيقاعات"), File(), "*.wav;*.aif;*.aiff;*.mp3;*.flac;*.ogg");
        chooser->launchAsync(FileBrowserComponent::openMode | FileBrowserComponent::canSelectFiles
                                 | FileBrowserComponent::canSelectMultipleItems,
            [this, dir](const FileChooser& fc) {
                if (fc.getResults().isEmpty()) return;
                for (auto& f : fc.getResults())
                    f.copyFileTo(dir.getNonexistentChildFile(f.getFileNameWithoutExtension(), f.getFileExtension()));
                refreshFolders();
                folders.box.selectRow(folders.items.indexOf(dir));
            });
    }
};
AudioProcessorEditor* Proc::createEditor() { return new Editor(*this); }
AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Proc(); }
