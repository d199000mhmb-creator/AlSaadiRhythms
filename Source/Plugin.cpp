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
        out.applyGain(volume);
    }

    void getStateInformation(MemoryBlock& d) override {
        XmlElement x("s");
        x.setAttribute("file", current.getFullPathName()); x.setAttribute("vol", (double) volume);
        x.setAttribute("speed", (double) speed); x.setAttribute("play", (bool) playing);
        copyXmlToBinary(x, d);
    }
    void setStateInformation(const void* d, int n) override {
        if (auto x = getXmlFromBinary(d, n)) {
            volume = (float) x->getDoubleAttribute("vol", 0.8); speed = (float) x->getDoubleAttribute("speed", 1.0);
            playing = x->getBoolAttribute("play");
            auto path = x->getStringAttribute("file");
            if (File::isAbsolutePath(path) && File(path).existsAsFile()) load(File(path));
        }
    }
    const String getName() const override { return "AlSaadi Rhythms"; }
    void prepareToPlay(double, int) override {}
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

struct List : ListBoxModel {
    ListBox box; Array<File> items; std::function<void(File)> onPick;
    List() { box.setModel(this); box.setRowHeight(30); }
    void set(Array<File> a) { items = a; box.deselectAllRows(); box.updateContent(); box.repaint(); }
    File selected() const { return items[box.getSelectedRow()]; }
    int getNumRows() override { return items.size(); }
    void paintListBoxItem(int row, Graphics& g, int w, int h, bool sel) override {
        if (sel) g.fillAll(Colour(0xff0b63ce));
        auto f = items[row];
        g.setColour(Colours::white); g.setFont(16.0f);
        g.drawText(f.isDirectory() ? f.getFileName() : f.getFileNameWithoutExtension(), 8, 0, w - 16, h, Justification::centredRight);
    }
    void selectedRowsChanged(int row) override { if (row >= 0 && onPick) onPick(items[row]); }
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
        auto& lf = getLookAndFeel();
        lf.setColour(ListBox::backgroundColourId, Colour(0xff0d1220));
        lf.setColour(TextButton::buttonColourId, Colour(0xff242c42));
        lf.setColour(TextButton::buttonOnColourId, Colour(0xff0b63ce));
        for (auto* c : std::initializer_list<Component*> { &folders.box, &files.box, &newFolder, &renFolder, &delFolder,
                 &import, &renFile, &delFile, &play, &stop, &half, &dbl, &midi, &vol, &beatsLabel, &beats })
            addAndMakeVisible(c);
        auto text = [](Button& b, const char* s) { b.setButtonText(ar(s)); };
        text(newFolder, "+ مجلد"); text(renFolder, "تسمية"); text(delFolder, "حذف");
        text(import, "+ استيراد إيقاع"); text(renFile, "تسمية"); text(delFile, "حذف");
        text(play, "تشغيل"); text(stop, "إيقاف"); text(half, "نصف السرعة"); text(dbl, "ضعف السرعة");
        text(midi, "اسحب MIDI إلى المشروع");
        beatsLabel.setText(ar("عدد النبضات:"), dontSendNotification);
        beats.setEditable(true);
        beats.setColour(Label::outlineColourId, Colours::grey);
        beats.onTextChange = [this] { p.setBeats(beats.getText().getDoubleValue()); sync(); };
        folders.onPick = [this](File) { refreshFiles(); };
        files.onPick = [this](File f) { p.load(f); sync(); };
        newFolder.onClick = [this] { ask(ar("مجلد جديد"), [this](String n) {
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
        setSize(760, 500);
        refreshFolders(); sync();
    }
    void paint(Graphics& g) override {
        g.fillAll(Colour(0xff151b2c));
        g.setColour(Colours::white); g.setFont(22.0f);
        g.drawText(ar("مكتبة إيقاعات الساعدي"), 0, 0, getWidth(), 44, Justification::centred);
        g.setFont(16.0f);
        g.drawText(ar("المجلدات"), 390, 44, 360, 24, Justification::centredRight);
        g.drawText(ar("الإيقاعات"), 10, 44, 360, 24, Justification::centredRight);
    }
    void resized() override {
        auto row = [](int x, int y, int w, std::initializer_list<Component*> cs) {
            int cw = w / (int) cs.size();
            for (auto* c : cs) { c->setBounds(x + 2, y, cw - 4, 30); x += cw; }
        };
        row(390, 70, 360, { &delFolder, &renFolder, &newFolder });
        row(10, 70, 360, { &delFile, &renFile, &import });
        folders.box.setBounds(390, 106, 360, 290); files.box.setBounds(10, 106, 360, 290);
        row(10, 406, 740, { &midi, &dbl, &half, &stop, &play });
        vol.setBounds(390, 452, 360, 30);
        beats.setBounds(150, 452, 80, 30); beatsLabel.setBounds(240, 452, 120, 30);
    }
private:
    Proc& p; List folders, files;
    TextButton newFolder, renFolder, delFolder, import, renFile, delFile, play, stop, half, dbl;
    DragMidi midi; Slider vol; Label beatsLabel, beats;
    std::unique_ptr<FileChooser> chooser; std::unique_ptr<AlertWindow> box;

    void sync() {
        play.setToggleState(p.playing, dontSendNotification);
        half.setToggleState(p.speed == 0.5f, dontSendNotification);
        dbl.setToggleState(p.speed == 2.0f, dontSendNotification);
        auto a = p.getLoop();
        beats.setText(a ? String(a->beats) : "-", dontSendNotification);
    }
    void refreshFolders() {
        auto a = libraryRoot().findChildFiles(File::findDirectories, false); a.sort();
        folders.set(a); refreshFiles();
    }
    void refreshFiles() {
        auto d = folders.selected();
        auto a = d.isDirectory() ? d.findChildFiles(File::findFiles, false, "*.wav;*.aif;*.aiff;*.mp3;*.flac;*.ogg") : Array<File>();
        a.sort(); files.set(a);
    }
    void ask(const String& title, std::function<void(String)> done) {
        box = std::make_unique<AlertWindow>(title, "", MessageBoxIconType::NoIcon);
        box->addTextEditor("n", "");
        box->addButton(ar("موافق"), 1, KeyPress(KeyPress::returnKey));
        box->addButton(ar("إلغاء"), 0, KeyPress(KeyPress::escapeKey));
        addAndMakeVisible(*box);
        box->centreAroundComponent(this, box->getWidth(), box->getHeight());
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
