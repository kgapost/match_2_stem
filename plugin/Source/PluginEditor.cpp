#include "PluginEditor.h"

using namespace tonematch;

namespace colours
{
const juce::Colour page { 0xff151515 }, panel { 0xff1e1e1e }, line { 0xff333333 }, ink { 0xffefefef }, soft { 0xffa3a3a3 },
    stem { 0xff338ced }, candidate { 0xffe76624 }, loaded { 0xff23405f };
}

static juce::Font font (float size, bool bold = false)
{
    return juce::Font (juce::FontOptions (size, bold ? juce::Font::bold : juce::Font::plain));
}

//==============================================================================
enum Columns { scoreColumn = 1, driveColumn, eqColumn, nameColumn };

ResultTable::ResultTable (Type t, const juce::String& titleText, const juce::String& helpText)
    : type (t), title (titleText), help (helpText)
{
    auto& header = table.getHeader();
    const auto flags = juce::TableHeaderComponent::visible | juce::TableHeaderComponent::resizable;
    header.addColumn (type == Type::amps ? "dB off" : "Match", scoreColumn, 56, 40, 90, flags);
    if (type == Type::amps)
    {
        header.addColumn ("Drive", driveColumn, 50, 40, 90, flags);
        header.addColumn ("EQ low/bell/high", eqColumn, 124, 80, 200, flags);
    }
    header.addColumn (type == Type::rigs ? "NAM with cab / TONEX preset" : type == Type::amps ? "NAM model" : "Cab IR", nameColumn, 200, 80, 2000, flags);
    header.setStretchToFitActive (true);
    table.setHeaderHeight (24);
    table.setRowHeight (22);
    table.getViewport()->setScrollBarsShown (true, false);
    table.setColour (juce::ListBox::backgroundColourId, colours::panel);
    addAndMakeVisible (table);
}

void ResultTable::show (const MatchList& list, std::shared_ptr<const Library> newLibrary, const juce::File& loaded)
{
    rows = list.rows;
    library = std::move (newLibrary);
    loadedPath = loaded.getFullPathName();
    table.updateContent();
    table.repaint();
    repaint();
}

juce::String ResultTable::getText (int row, int column) const
{
    if (library == nullptr || ! juce::isPositiveAndBelow (row, (int) rows.size()))
        return {};
    const auto& m = rows[(size_t) row];
    const auto& e = library->entries[(size_t) m.entry];
    switch (column)
    {
        case scoreColumn: return type == Type::amps ? juce::String (m.score, 2) : juce::String (juce::roundToInt (m.score)) + "%";
        case driveColumn: return e.drive < 0 ? "?" : juce::String (juce::roundToInt (e.drive * 100)) + "%";
        case eqColumn:
        {
            juce::StringArray parts;
            for (double g : m.gains)
                parts.add ((g > 0.049 ? "+" : "") + juce::String (std::abs (g) < 0.05 ? 0.0 : g, 1));
            return parts.joinIntoString (" / ");
        }
        case nameColumn: return (e.kind == Entry::Kind::tonex ? "TONEX: " : "") + e.name + (m.twins > 0 ? "  (+" + juce::String (m.twins) + " alike)" : "");
        default: return {};
    }
}

void ResultTable::paintRowBackground (juce::Graphics& g, int row, int, int, bool selected)
{
    const bool isLoaded = library != nullptr && juce::isPositiveAndBelow (row, (int) rows.size())
                          && library->entries[(size_t) rows[(size_t) row].entry].path == loadedPath;
    g.fillAll (isLoaded ? colours::loaded : selected ? colours::line : colours::panel);
}

void ResultTable::paintCell (juce::Graphics& g, int row, int column, int width, int height, bool)
{
    g.setColour (column == nameColumn || column == scoreColumn ? colours::ink : colours::soft);
    g.setFont (font (13.5f));
    g.drawText (getText (row, column), 4, 0, width - 6, height,
                column == nameColumn ? juce::Justification::centredLeft : juce::Justification::centred, true);
}

juce::String ResultTable::getCellTooltip (int row, int)
{
    return library != nullptr && juce::isPositiveAndBelow (row, (int) rows.size()) ? library->entries[(size_t) rows[(size_t) row].entry].path
                                                                                   : juce::String();
}

void ResultTable::choose (int row)
{
    if (onChoose != nullptr && library != nullptr && juce::isPositiveAndBelow (row, (int) rows.size()))
    {
        const auto keepAlive = library;
        const auto match = rows[(size_t) row];
        onChoose (match, keepAlive->entries[(size_t) match.entry]);
    }
}

void ResultTable::paint (juce::Graphics& g)
{
    auto area = getLocalBounds().removeFromTop (38);
    g.setColour (colours::ink);
    g.setFont (font (15.0f, true));
    g.drawText (title, area.removeFromTop (20), juce::Justification::centredLeft);
    g.setColour (colours::soft);
    g.setFont (font (12.5f));
    g.drawText (help, area, juce::Justification::topLeft);
}

void ResultTable::resized() { table.setBounds (getLocalBounds().withTrimmedTop (40)); }

//==============================================================================
void CurveView::show (const MatchList& list, const Match* match, const juce::String& newTitle)
{
    frequencies = list.frequencies;
    stem = list.stem;
    candidate = match != nullptr ? match->curve : std::vector<float>();
    title = newTitle;
    repaint();
}

void CurveView::paint (juce::Graphics& g)
{
    g.fillAll (colours::panel);
    auto area = getLocalBounds().reduced (12, 8);
    auto top = area.removeFromTop (18);
    g.setFont (font (13.0f));
    if (frequencies.empty() || candidate.size() != frequencies.size())
    {
        g.setColour (colours::soft);
        g.drawText ("The stem and the chosen tone are compared here after a match.", getLocalBounds(), juce::Justification::centred);
        return;
    }

    auto legend = [&] (juce::Colour c, const juce::String& text, int width)
    {
        auto r = top.removeFromRight (width);
        g.setColour (c);
        g.fillRect (r.removeFromLeft (16).withSizeKeepingCentre (14, 3));
        g.setColour (colours::soft);
        g.drawText (text, r.withTrimmedLeft (4), juce::Justification::centredLeft);
    };
    legend (colours::candidate, "Candidate", 90);
    legend (colours::stem, "Stem", 60);
    g.setColour (colours::ink);
    g.drawText (title, top, juce::Justification::centredLeft, true);

    auto labels = area.removeFromBottom (16);
    area.removeFromLeft (30);
    auto plot = area.toFloat().reduced (0, 4);
    float lo = 0, hi = 0;
    for (const auto* v : { &stem, &candidate })
        for (float y : *v)
        {
            lo = juce::jmin (lo, y);
            hi = juce::jmax (hi, y);
        }
    const float span = juce::jmax (1.0f, hi - lo), step = span > 40 ? 20.0f : span > 16 ? 10.0f : span > 6 ? 4.0f : 2.0f;
    const float logLo = std::log (frequencies.front()), logHi = std::log (frequencies.back());
    auto x = [&] (float f) { return plot.getX() + plot.getWidth() * (std::log (f) - logLo) / (logHi - logLo); };
    auto y = [&] (float db) { return plot.getBottom() - plot.getHeight() * (db - lo) / span; };

    g.setFont (font (11.5f));
    for (float db = std::ceil (lo / step) * step; db <= hi; db += step)
    {
        g.setColour (colours::line);
        g.drawHorizontalLine (juce::roundToInt (y (db)), plot.getX(), plot.getRight());
        g.setColour (colours::soft);
        g.drawText (juce::String (juce::roundToInt (db)) + " dB", juce::Rectangle<float> (plot.getX() - 38, y (db) - 7, 34, 14), juce::Justification::centredRight);
    }
    for (float f : { 125.0f, 250.0f, 500.0f, 1000.0f, 2000.0f, 4000.0f, 8000.0f })
        if (f >= frequencies.front() && f <= frequencies.back())
        {
            g.setColour (colours::line);
            g.drawVerticalLine (juce::roundToInt (x (f)), plot.getY(), plot.getBottom());
            g.setColour (colours::soft);
            g.drawText (f >= 1000 ? juce::String (juce::roundToInt (f / 1000)) + "k" : juce::String (juce::roundToInt (f)),
                        juce::Rectangle<int> (juce::roundToInt (x (f)) - 20, labels.getY(), 40, labels.getHeight()), juce::Justification::centred);
        }

    auto draw = [&] (const std::vector<float>& values, juce::Colour c)
    {
        juce::Path p;
        for (size_t i = 0; i < values.size(); ++i)
            i == 0 ? p.startNewSubPath (x (frequencies[i]), y (values[i])) : p.lineTo (x (frequencies[i]), y (values[i]));
        g.setColour (c);
        g.strokePath (p, juce::PathStrokeType (2.0f, juce::PathStrokeType::curved));
    };
    draw (candidate, colours::candidate);
    draw (stem, colours::stem);
}

//==============================================================================
EqView::EqView (ToneMatchProcessor& p)
    : processor (p), onAttachment (p.parameters, "eq", on), cutsAttachment (p.parameters, "cuts", cuts), designAttachment (p.parameters, "design", design)
{
    on.setTooltip ("Applies this EQ to the sound.");
    cuts.setTooltip ("Includes the highpass and the lowpass, at the Ignore below and Ignore above frequencies.");
    design.setTooltip ("Designs a low shelf, a wide bell and a high shelf, within the EQ limit, that bring the cab closer to the stem. "
                       "Play your guitar for about 10 seconds so that it can hear what goes into the cab.");
    listen.setTooltip ("Listens again, for example after changing your amp or guitar.");
    listen.onClick = [this] { processor.startListening(); };
    addAndMakeVisible (listen);
    for (auto* b : { &on, &cuts, &design })
    {
        b->onStateChange = [this]
        {
            listen.setEnabled (design.getToggleState());
            repaint();
        };
        addAndMakeVisible (b);
    }
    listen.setEnabled (design.getToggleState());
}

void EqView::resized()
{
    auto top = getLocalBounds().reduced (12, 6).withTrimmedTop (22).removeFromTop (22);
    design.setBounds (top.removeFromLeft (76));
    listen.setBounds (top.removeFromLeft (64));
    on.setBounds (top.removeFromRight (50));
    cuts.setBounds (top.removeFromRight (62));
}

void EqView::paint (juce::Graphics& g)
{
    g.fillAll (colours::panel);
    auto area = getLocalBounds().reduced (12, 8);
    const auto top = area.removeFromTop (18);
    area.removeFromTop (28);
    const auto& eq = processor.getEq();
    const auto heading = ! processor.isListening() ? eq.title
                                                   : "Listening: play your guitar (" + juce::String ((int) processor.getSecondsHeard()) + " of "
                                                         + juce::String ((int) InputListener::secondsNeeded) + " s)";
    g.setFont (font (13.0f));
    g.setColour (colours::ink);
    if (! eq.valid)
    {
        g.drawText (processor.isListening() ? heading : "EQ", top, juce::Justification::centredLeft);
        g.setColour (colours::soft);
        g.drawFittedText (eq.title.isNotEmpty() ? eq.title : "The EQ is shown here after a match.", area, juce::Justification::centred, 2);
        return;
    }
    g.drawText (heading, top, juce::Justification::centredLeft, true);

    const bool isOn = on.getToggleState(), withCuts = cuts.getToggleState();
    const double rate = processor.getCurrentRate();
    auto active = [&] (int band) { return withCuts || (band != highpass && band != lowpass); };

    // one column per band: name, frequency, gain
    static const char* const names[] = { "Highpass", "Low shelf", "Bell", "High shelf", "Lowpass" };
    auto table = area.removeFromBottom (44);
    const int column = table.getWidth() / numEqBands;
    g.setFont (font (11.5f));
    for (int band = 0; band < numEqBands; ++band)
    {
        auto cell = table.removeFromLeft (column);
        const double hz = eq.values.hz[(size_t) band], gain = eq.values.gain[(size_t) band];
        g.setColour (colours::soft);
        g.drawText (names[band], cell.removeFromTop (14), juce::Justification::centred);
        g.setColour (active (band) ? colours::ink : colours::soft);
        g.drawText (hz >= 1000 ? juce::String (hz / 1000, 1) + " kHz" : juce::String (juce::roundToInt (hz)) + " Hz", cell.removeFromTop (14), juce::Justification::centred);
        const auto text = band == highpass || band == lowpass ? juce::String (withCuts ? "12 dB/oct" : "off")
                                                              : (gain > 0.049 ? "+" : "") + juce::String (std::abs (gain) < 0.05 ? 0.0 : gain, 1) + " dB";
        g.drawText (text, cell.removeFromTop (14), juce::Justification::centred);
    }

    area.removeFromBottom (4);
    auto labels = area.removeFromBottom (14);
    area.removeFromLeft (30);
    const auto plot = area.toFloat().reduced (0, 4);
    const double range = juce::jmax (6.0, std::ceil (processor.settings.eqDb * 1.5));
    auto x = [&] (double hz) { return plot.getX() + plot.getWidth() * (float) (std::log (hz / 20) / std::log (1000.0)); };
    auto y = [&] (double db) { return plot.getCentreY() - plot.getHeight() / 2 * (float) (db / range); };

    const double step = range > 12 ? 6 : 3;
    for (double db = -std::floor (range / step) * step; db <= range; db += step)
    {
        g.setColour (juce::approximatelyEqual (db, 0.0) ? colours::soft.withAlpha (0.6f) : colours::line);
        g.drawHorizontalLine (juce::roundToInt (y (db)), plot.getX(), plot.getRight());
        g.setColour (colours::soft);
        g.drawText ((db > 0 ? "+" : "") + juce::String (juce::roundToInt (db)), juce::Rectangle<float> (plot.getX() - 34, y (db) - 7, 28, 14), juce::Justification::centredRight);
    }
    for (int hz : { 50, 100, 200, 500, 1000, 2000, 5000, 10000 })
    {
        g.setColour (colours::line);
        g.drawVerticalLine (juce::roundToInt (x (hz)), plot.getY(), plot.getBottom());
        g.setColour (colours::soft);
        g.drawText (hz >= 1000 ? juce::String (hz / 1000) + "k" : juce::String (hz), juce::Rectangle<int> (juce::roundToInt (x (hz)) - 18, labels.getY(), 36, 14), juce::Justification::centred);
    }

    std::array<Biquad, numEqBands> filters;
    for (int band = 0; band < numEqBands; ++band)
        filters[(size_t) band] = eq.values.design (band, rate);
    auto trace = [&] (auto&& decibels)
    {
        juce::Path p;
        for (float px = plot.getX(); px <= plot.getRight(); px += 1.0f)
        {
            const double hz = juce::jmin (rate * 0.499, 20 * std::pow (1000.0, (double) ((px - plot.getX()) / plot.getWidth())));
            const float py = y (juce::jmax (-range * 4, (double) decibels (hz)));
            px == plot.getX() ? p.startNewSubPath (px, py) : p.lineTo (px, py);
        }
        return p;
    };
    auto total = [&] (double hz)
    {
        double sum = 0;
        for (int band = 0; band < numEqBands; ++band)
            if (active (band))
                sum += filters[(size_t) band].getDecibels (hz, rate);
        return sum;
    };

    juce::Graphics::ScopedSaveState clip (g);
    g.reduceClipRegion (plot.getSmallestIntegerContainer());
    g.setColour (colours::soft.withAlpha (0.7f));
    for (int band = 0; band < numEqBands; ++band)
        if (active (band))
            g.strokePath (trace ([&] (double hz) { return filters[(size_t) band].getDecibels (hz, rate); }), juce::PathStrokeType (1.0f));

    const auto colour = isOn ? colours::candidate : colours::soft;
    auto fill = trace (total);
    const auto line = fill;
    fill.lineTo (plot.getRight(), y (0));
    fill.lineTo (plot.getX(), y (0));
    fill.closeSubPath();
    g.setColour (colour.withAlpha (0.18f));
    g.fillPath (fill);
    g.setColour (colour);
    g.strokePath (line, juce::PathStrokeType (2.0f, juce::PathStrokeType::curved));
    for (int band = 0; band < numEqBands; ++band)
        if (active (band))
        {
            const double hz = eq.values.hz[(size_t) band];
            g.fillEllipse (juce::Rectangle<float> (8, 8).withCentre ({ x (hz), y (total (hz)) }));
        }
}

//==============================================================================
ToneMatchEditor::ToneMatchEditor (ToneMatchProcessor& p)
    : AudioProcessorEditor (p), processor (p),
      cabs (ResultTable::Type::cabs, "1. Cab", "Same resonances. Broad EQ is ignored."),
      amps (ResultTable::Type::amps, "2. Amp for this cab", "Whole tone, after the EQ allowed above."),
      rigs (ResultTable::Type::rigs, "Or: complete rigs", "Amp and cab in one, same resonances."),
      eqView (p),
      inputAttachment (p.parameters, "input", input), outputAttachment (p.parameters, "output", output)
{
    look.setColourScheme (juce::LookAndFeel_V4::getDarkColourScheme());
    look.setColour (juce::ResizableWindow::backgroundColourId, colours::page);
    look.setColour (juce::TextButton::buttonColourId, colours::line);
    look.setColour (juce::TableHeaderComponent::backgroundColourId, colours::page);
    look.setColour (juce::TableHeaderComponent::textColourId, colours::soft);
    look.setColour (juce::TableHeaderComponent::outlineColourId, colours::line);
    look.setColour (juce::Slider::trackColourId, colours::loaded);
    look.setColour (juce::Slider::backgroundColourId, colours::panel);
    look.setColour (juce::Label::textColourId, colours::ink);
    look.setColour (juce::TextEditor::backgroundColourId, colours::panel);
    look.setColour (juce::ComboBox::backgroundColourId, colours::panel);
    setLookAndFeel (&look);

    for (auto* c : std::initializer_list<juce::Component*> { &libraryButton, &stemButton, &matchButton, &libraryLabel, &stemLabel, &statusLabel,
                                                            &filterLabel, &filter, &drive, &cabs, &amps, &rigs, &curve, &eqView, &namTitle, &irTitle,
                                                            &namLabel, &irLabel, &inputLabel, &outputLabel, &namOpen, &irOpen, &namClear, &irClear,
                                                            &input, &output })
        addAndMakeVisible (c);

    matchButton.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff1b64be));
    matchButton.onClick = [this] { processor.startMatch(); };
    libraryButton.onClick = [this]
    { chooseFile ("Choose the library made by scan_library.py", processor.getLibraryFile(), "*.tmlib", [this] (juce::File f) { processor.setLibraryFile (f); }); };
    stemButton.onClick = [this]
    { chooseFile ("Choose a guitar stem", processor.getStemFile(), "*.wav;*.aif;*.aiff;*.flac;*.mp3;*.ogg", [this] (juce::File f) { processor.setStemFile (f); }); };

    addSetting (low, "Ignore below", "Frequencies below this are ignored. Raise it to about 400 Hz when the stem uses few notes.", 20, 2000, 1, 200, " Hz", processor.settings.low);
    addSetting (high, "Ignore above", "Frequencies above this are ignored.", 1000, 20000, 10, 6000, " Hz", processor.settings.high);
    addSetting (broad, "EQ is wider than", "Cab and rig lists: anything wider than this counts as EQ and is ignored.", 0.4, 3, 0.05, 1.25, " oct", processor.settings.broad);
    addSetting (lowShelf, "Low shelf", "Amp list: a low shelf you are willing to apply afterwards.", 40, 1000, 1, 200, " Hz", processor.settings.lowShelf);
    addSetting (bell, "Bell", "Amp list: a bell (Q 1) you are willing to apply afterwards.", 100, 6000, 1, 800, " Hz", processor.settings.bell);
    addSetting (highShelf, "High shelf", "Amp list: a high shelf you are willing to apply afterwards.", 1000, 12000, 10, 4000, " Hz", processor.settings.highShelf);
    addSetting (eqDb, "EQ limit", "Amp list: largest boost or cut of each EQ band.", 0, 12, 0.1, 3, " dB", processor.settings.eqDb);

    filterLabel.setText ("Filter", juce::dontSendNotification);
    filterLabel.setColour (juce::Label::textColourId, colours::soft);
    filterLabel.setFont (font (12.5f));
    filter.setText (processor.settings.filter, false);
    filter.setTextToShowWhenEmpty ("e.g. V30 -bass", colours::soft);
    filter.setTooltip ("Words that must be in the file path. Put - in front of a word to leave it out.");
    filter.onTextChange = [this] { processor.settings.filter = filter.getText(); };
    filter.onReturnKey = [this] { processor.startMatch(); };

    drive.addItemList ({ "Any drive", "Clean (under 30%)", "Crunch (30-70%)", "High gain (over 70%)" }, 1);
    drive.setSelectedId (processor.minDrive > 0.5f ? 4 : processor.minDrive > 0.1f ? 3 : processor.maxDrive < 0.5f ? 2 : 1, juce::dontSendNotification);
    drive.setTooltip ("How much the amp distorts. A spectrum cannot tell this, so choose what you hear in the stem.");
    drive.onChange = [this]
    {
        const float limits[4][2] = { { 0, 1 }, { 0, 0.3f }, { 0.3f, 0.7f }, { 0.7f, 1 } };
        const auto i = (size_t) juce::jlimit (0, 3, drive.getSelectedId() - 1);
        processor.minDrive = limits[i][0];
        processor.maxDrive = limits[i][1];
        processor.rankAmpsFor (processor.getResults().cabEntry);
    };

    auto report = [this] (const juce::String& error, const juce::String& success) { processor.setStatus (error.isEmpty() ? success : error); };
    cabs.onChoose = [this, report] (const Match& m, const Entry& e)
    {
        const auto error = processor.loadIr (juce::File (e.path));
        processor.rankAmpsFor (m.entry);
        shownList = &processor.getResults().cabs;
        shownEntry = m.entry;
        report (error, "Cab: " + e.name + ". The amp list now fits this cab.");
    };
    amps.onChoose = [this, report] (const Match& m, const Entry& e)
    {
        shownList = &processor.getResults().amps;
        shownEntry = m.entry;
        report (processor.loadNam (juce::File (e.path)), "Amp: " + e.name);
    };
    rigs.onChoose = [this, report] (const Match& m, const Entry& e)
    {
        shownList = &processor.getResults().rigs;
        shownEntry = m.entry;
        if (e.kind == Entry::Kind::tonex)
        {
            processor.useTonex (m.entry);
            return processor.setStatus ("Open \"" + e.name + "\" in TONEX and put TONEX before this plugin. The amp and cab here are off; only the EQ is applied.");
        }
        const auto error = processor.loadNam (juce::File (e.path));
        if (error.isEmpty())
            processor.clearIr();
        report (error, "Rig: " + e.name + ". It includes a cab, so the cab IR is off.");
    };

    for (auto* l : { &libraryLabel, &stemLabel, &statusLabel, &namLabel, &irLabel })
        l->setFont (font (13.5f));
    for (auto* l : { &namTitle, &irTitle, &inputLabel, &outputLabel })
    {
        l->setFont (font (12.5f));
        l->setColour (juce::Label::textColourId, colours::soft);
    }
    statusLabel.setColour (juce::Label::textColourId, colours::soft);
    namTitle.setText ("Amp (NAM)", juce::dontSendNotification);
    irTitle.setText ("Cab (IR)", juce::dontSendNotification);
    inputLabel.setText ("Input", juce::dontSendNotification);
    outputLabel.setText ("Output", juce::dontSendNotification);
    namOpen.onClick = [this, report]
    { chooseFile ("Open a NAM model", processor.getNamFile(), "*.nam", [this, report] (juce::File f) { report (processor.loadNam (f), "Amp: " + f.getFileName()); }); };
    irOpen.onClick = [this, report]
    { chooseFile ("Open a cab IR", processor.getIrFile(), "*.wav;*.aif;*.aiff;*.flac", [this, report] (juce::File f) { report (processor.loadIr (f), "Cab: " + f.getFileName()); }); };
    namClear.onClick = [this] { processor.clearNam(); };
    irClear.onClick = [this] { processor.clearIr(); };
    for (auto* s : { &input, &output })
    {
        s->setSliderStyle (juce::Slider::LinearBar);
        s->setTextValueSuffix (" dB");
    }

    processor.addChangeListener (this);
    refresh();
    setResizable (true, true);
    setResizeLimits (1000, 600, 2400, 1600);
    setSize (1120, 720);
}

ToneMatchEditor::~ToneMatchEditor()
{
    processor.removeChangeListener (this);
    setLookAndFeel (nullptr);
}

void ToneMatchEditor::addSetting (juce::Slider& s, const juce::String& name, const juce::String& tip, double lo, double hi, double step,
                                  double mid, const juce::String& suffix, double& target)
{
    s.setSliderStyle (juce::Slider::LinearBar);
    s.setRange (lo, hi, step);
    s.setSkewFactorFromMidPoint (mid);
    s.setTextValueSuffix (suffix);
    s.setTooltip (tip + " Double-click the number to type.");
    s.setValue (target, juce::dontSendNotification);
    s.onValueChange = [this, &s, &target]
    {
        target = s.getValue();
        processor.updateEq();
        startTimer (300); // the amp list is longer work: wait until the slider rests
    };
    settingNames.push_back ({ &s, name });
    addAndMakeVisible (s);
}

void ToneMatchEditor::chooseFile (const juce::String& title, const juce::File& start, const juce::String& pattern, std::function<void (juce::File)> use)
{
    chooser = std::make_unique<juce::FileChooser> (title, start, pattern);
    chooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
                          [use = std::move (use)] (const juce::FileChooser& c)
                          {
                              if (c.getResult().existsAsFile())
                                  use (c.getResult());
                          });
}

void ToneMatchEditor::timerCallback()
{
    stopTimer();
    processor.rankAmpsFor (processor.getResults().cabEntry);
}

void ToneMatchEditor::refresh()
{
    eqView.repaint();
    const auto& r = processor.getResults();
    auto text = [] (juce::Label& l, const juce::File& f, const juce::String& none)
    {
        l.setText (f == juce::File() ? none : f.getFileName(), juce::dontSendNotification);
        l.setTooltip (f.getFullPathName());
    };
    text (libraryLabel, processor.getLibraryFile(), "none");
    text (stemLabel, processor.getStemFile(), "none: drop a file anywhere in this window");
    text (namLabel, processor.getNamFile(), "off");
    text (irLabel, processor.getIrFile(), "off");
    statusLabel.setText (processor.getStatus(), juce::dontSendNotification);
    statusLabel.setTooltip (processor.getStatus());
    matchButton.setEnabled (! processor.isMatching());
    matchButton.setButtonText (processor.isMatching() ? "Matching..." : "Match");

    cabs.show (r.cabs, r.library, processor.getIrFile());
    amps.show (r.amps, r.library, processor.getNamFile());
    rigs.show (r.rigs, r.library, processor.getNamFile());

    if (r.library == nullptr)
        return;
    auto find = [this] (const MatchList& list) -> const Match*
    {
        for (const auto& m : list.rows)
            if (m.entry == shownEntry)
                return &m;
        return nullptr;
    };
    const Match* shown = shownList != nullptr ? find (*shownList) : nullptr;
    if (shown == nullptr) // nothing chosen yet, or a new match: show the best cab, else the best rig
    {
        shownList = ! r.cabs.rows.empty() ? &r.cabs : &r.rigs;
        shown = shownList->rows.empty() ? nullptr : &shownList->rows.front();
        shownEntry = shown != nullptr ? shown->entry : -1;
    }
    if (shown != nullptr)
        curve.show (*shownList, shown, juce::String (shownList == &r.amps ? "Whole tone: " : "Resonances: ") + r.library->entries[(size_t) shown->entry].name);
}

//==============================================================================
bool ToneMatchEditor::isInterestedInFileDrag (const juce::StringArray& files)
{
    return files.size() == 1 && juce::File (files[0]).hasFileExtension ("wav;aif;aiff;flac;mp3;ogg;tmlib");
}

void ToneMatchEditor::filesDropped (const juce::StringArray& files, int, int)
{
    setDragging (false);
    const juce::File f (files[0]);
    if (f.hasFileExtension ("tmlib"))
        return processor.setLibraryFile (f);
    processor.setStemFile (f);
    processor.startMatch();
}

void ToneMatchEditor::setDragging (bool shouldShow)
{
    dragging = shouldShow;
    repaint();
}

void ToneMatchEditor::paint (juce::Graphics& g)
{
    g.fillAll (colours::page);
    g.setColour (colours::ink);
    g.setFont (font (20.0f, true));
    g.drawText ("Tone Match", 16, 10, 130, 30, juce::Justification::centredLeft);
    g.setColour (colours::soft);
    g.setFont (font (12.5f));
    for (const auto& [slider, name] : settingNames)
        g.drawText (name, slider->getBounds().translated (0, -18).withHeight (16), juce::Justification::centredLeft);
}

void ToneMatchEditor::paintOverChildren (juce::Graphics& g)
{
    if (dragging)
    {
        g.setColour (colours::stem);
        g.drawRect (getLocalBounds(), 4);
    }
}

void ToneMatchEditor::resized()
{
    auto area = getLocalBounds().reduced (16, 10);

    auto top = area.removeFromTop (30);
    top.removeFromLeft (134);
    matchButton.setBounds (top.removeFromRight (120));
    top.removeFromRight (12);
    auto half = top.removeFromLeft (top.getWidth() * 2 / 5);
    libraryButton.setBounds (half.removeFromLeft (84));
    libraryLabel.setBounds (half);
    stemButton.setBounds (top.removeFromLeft (76));
    stemLabel.setBounds (top);

    area.removeFromTop (26);
    auto options = area.removeFromTop (24);
    auto filterArea = options.removeFromRight (options.getWidth() / 5);
    filterLabel.setBounds (filterArea.translated (-5, -20).withHeight (18));
    filter.setBounds (filterArea);
    options.removeFromRight (10);
    const int each = options.getWidth() / (int) settingNames.size();
    for (const auto& [slider, name] : settingNames)
        slider->setBounds (options.removeFromLeft (each).withTrimmedRight (8));

    area.removeFromTop (12);
    statusLabel.setBounds (area.removeFromBottom (22).translated (-4, 0));
    area.removeFromBottom (4);
    auto bottom = area.removeFromBottom (juce::jlimit (190, 330, area.getHeight() * 45 / 100));
    area.removeFromBottom (12);

    const int gap = 12, width = (area.getWidth() - 2 * gap) / 3;
    cabs.setBounds (area.removeFromLeft (width - 20));
    area.removeFromLeft (gap);
    amps.setBounds (area.removeFromLeft (width + 60));
    area.removeFromLeft (gap);
    rigs.setBounds (area);
    drive.setBounds (amps.getBounds().removeFromTop (24).removeFromRight (150));

    auto side = bottom.removeFromRight (330);
    bottom.removeFromRight (16);
    curve.setBounds (bottom.removeFromLeft ((bottom.getWidth() - gap) / 2));
    bottom.removeFromLeft (gap);
    eqView.setBounds (bottom);

    auto slot = [&side] (juce::Label& title, juce::Label& name, juce::TextButton& open, juce::TextButton& clear)
    {
        auto head = side.removeFromTop (22);
        clear.setBounds (head.removeFromRight (44));
        head.removeFromRight (6);
        open.setBounds (head.removeFromRight (66));
        title.setBounds (head.translated (-5, 0));
        name.setBounds (side.removeFromTop (24).translated (-5, 0));
        side.removeFromTop (8);
    };
    slot (namTitle, namLabel, namOpen, namClear);
    slot (irTitle, irLabel, irOpen, irClear);
    for (auto [label, slider] : { std::pair { &inputLabel, &input }, std::pair { &outputLabel, &output } })
    {
        auto line = side.removeFromTop (24);
        label->setBounds (line.removeFromLeft (60).translated (-5, 0));
        slider->setBounds (line);
        side.removeFromTop (6);
    }
}
