#pragma once

#include <juce_audio_utils/juce_audio_utils.h>

#include "PluginProcessor.h"

/** One ranked list. */
class ResultTable final : public juce::Component, private juce::TableListBoxModel
{
public:
    enum class Type { cabs, amps, rigs };

    ResultTable (Type, const juce::String& title, const juce::String& help);

    void show (const tonematch::MatchList&, std::shared_ptr<const tonematch::Library>, const juce::File& loaded);
    std::function<void (const tonematch::Match&, const tonematch::Entry&)> onChoose;

    void paint (juce::Graphics&) override;
    void resized() override;

private:
    int getNumRows() override { return (int) rows.size(); }
    void paintRowBackground (juce::Graphics&, int, int, int, bool) override;
    void paintCell (juce::Graphics&, int, int, int, int, bool) override;
    void cellClicked (int row, int, const juce::MouseEvent&) override { choose (row); }
    void returnKeyPressed (int row) override { choose (row); }
    juce::String getCellTooltip (int, int) override;
    void choose (int row);
    juce::String getText (int row, int column) const;

    const Type type;
    const juce::String title, help;
    std::vector<tonematch::Match> rows;
    std::shared_ptr<const tonematch::Library> library;
    juce::String loadedPath;
    juce::TableListBox table { {}, this };
};

/** Stem against the chosen candidate. */
class CurveView final : public juce::Component
{
public:
    void show (const tonematch::MatchList&, const tonematch::Match*, const juce::String& title);
    void paint (juce::Graphics&) override;

private:
    std::vector<float> frequencies, stem, candidate;
    juce::String title;
};

/** The EQ that is applied: every band and the sum of them. */
class EqView final : public juce::Component
{
public:
    explicit EqView (ToneMatchProcessor&);
    void paint (juce::Graphics&) override;
    void resized() override;

private:
    ToneMatchProcessor& processor;
    juce::ToggleButton on { "On" }, cuts { "Cuts" }, design { "Design" };
    juce::TextButton listen { "Listen" };
    juce::AudioProcessorValueTreeState::ButtonAttachment onAttachment, cutsAttachment, designAttachment;
};

class ToneMatchEditor final : public juce::AudioProcessorEditor,
                              public juce::FileDragAndDropTarget,
                              private juce::ChangeListener,
                              private juce::Timer
{
public:
    explicit ToneMatchEditor (ToneMatchProcessor&);
    ~ToneMatchEditor() override;

    void paint (juce::Graphics&) override;
    void paintOverChildren (juce::Graphics&) override;
    void resized() override;

    bool isInterestedInFileDrag (const juce::StringArray&) override;
    void fileDragEnter (const juce::StringArray&, int, int) override { setDragging (true); }
    void fileDragExit (const juce::StringArray&) override { setDragging (false); }
    void filesDropped (const juce::StringArray&, int, int) override;

private:
    void changeListenerCallback (juce::ChangeBroadcaster*) override { refresh(); }
    void timerCallback() override;
    void refresh();
    void setDragging (bool);
    void chooseFile (const juce::String& title, const juce::File& start, const juce::String& pattern, std::function<void (juce::File)>);
    void addSetting (juce::Slider&, const juce::String& name, const juce::String& tip, double lo, double hi, double step,
                     double mid, const juce::String& suffix, double& target);

    ToneMatchProcessor& processor;
    juce::LookAndFeel_V4 look;
    juce::TooltipWindow tooltips { this, 500 };

    juce::TextButton libraryButton { "Library..." }, stemButton { "Stem..." }, matchButton { "Match" };
    juce::Label libraryLabel, stemLabel, statusLabel, filterLabel;
    juce::Slider low, high, broad, lowShelf, bell, highShelf, eqDb;
    std::vector<std::pair<juce::Slider*, juce::String>> settingNames;
    juce::TextEditor filter;
    juce::ComboBox drive;

    ResultTable cabs, amps, rigs;
    CurveView curve;
    EqView eqView;
    const tonematch::MatchList* shownList = nullptr;
    int shownEntry = -1;

    juce::Label namTitle, irTitle, namLabel, irLabel, inputLabel, outputLabel;
    juce::TextButton namOpen { "Open..." }, irOpen { "Open..." }, namClear { "Off" }, irClear { "Off" };
    juce::Slider input, output;
    juce::AudioProcessorValueTreeState::SliderAttachment inputAttachment, outputAttachment;
    std::unique_ptr<juce::FileChooser> chooser;
    bool dragging = false;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (ToneMatchEditor)
};
