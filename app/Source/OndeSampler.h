// Onde Échantillonneur : instrument qui joue des sons enregistrés (bibliothèques au format SFZ, le format ouvert des
// banques d'échantillons). Couches de vélocité, variations (round robin, aléatoire), échantillons de relâchement,
// articulations par touches de commutation (keyswitch), boucles, enveloppes, groupes exclusifs, pédale de sustain.
// Les échantillons sont chargés en mémoire en arrière-plan ; le son continue pendant le chargement.
#pragma once
#include "OndeEffects.h"

namespace sfz
{
    struct Region
    {
        juce::File sample;
        int lokey = 0, hikey = 127, keycenter = 60, lovel = 1, hivel = 127, transpose = 0;
        int seqLength = 1, seqPosition = 1, group = 0, offBy = 0;
        int swLast = -1, swLokey = -1, swHikey = -1;      // articulation : dernière touche de commutation jouée
        float lorand = 0.0f, hirand = 1.0f;
        float volume = 0.0f, tune = 0.0f, pan = 0.0f, ampVeltrack = 100.0f;
        float attack = 0.001f, decay = 0.0f, sustain = 100.0f, release = 0.05f, hold = 0.0f;
        bool releaseTrigger = false, oneShot = false, loop = false;
        int trigger = 0;                                  // 0 attaque, 1 relâchement, 2 première note (first), 3 note liée (legato)
        juce::int64 offset = 0, end = -1, loopStart = 0, loopEnd = -1;
        float pitchKeytrack = 100.0f;
        float delay = 0.0f;                               // départ retardé (accords grattés, bruits)
        std::vector<std::pair<int, float>> velCurve;      // amp_velcurve_N : niveau selon la vélocité
        std::vector<std::tuple<int, float, float>> ccRanges;   // loccN / hiccN : joue seulement si le contrôleur N est dans la plage
        // Zone « silence » (sample=*silence) : ne joue rien mais coupe son groupe exclusif (étouffement de charleston).
        bool silence = false;
        int offMode = 0;                                  // coupée par off_by / polyphonie : 0 rapide, 1 avec son relâchement, 2 off_time
        float offTime = 0.006f;
        int notePolyphony = 0, polyphony = 0;             // 0 : sans limite
        struct Fade { int cc; float lo, hi; bool in; };   // xfin_loccN / xfout_hiccN… : fondus pilotés par contrôleur
        std::vector<Fade> ccFades;
        float xfVel[4] { -1, -1, -1, -1 };                // xfin_lovel, xfin_hivel, xfout_lovel, xfout_hivel
        float rtDecay = 0.0f;                             // relâchement : -N dB par seconde de note tenue
        float ampRandom = 0.0f;                           // variation aléatoire du niveau (dB)
        int offsetRandom = 0;
    };

    struct Sample { juce::AudioBuffer<float> data; double rate = 44100.0; };

    struct Instrument
    {
        juce::String name;
        juce::File file;
        std::vector<Region> regions;
        std::map<juce::String, std::shared_ptr<Sample>> samples;   // par chemin complet
        int swDefault = -1, swLo = -1, swHi = -1;                   // touches de commutation (articulations)
        juce::StringArray articulations;                            // noms des articulations (sw_label), par touche
        std::array<juce::String, 128> keyswitchNames;
        std::array<float, 128> ccDefaults {};                     // set_ccN : valeurs de départ des contrôleurs
        // Extension Onde (<control> onde_remap_N=M onde_retune_N=cents) : la touche N joue la touche M (accordée), pour
        // ranger une batterie selon la norme General MIDI.
        std::array<int, 128> remap;
        std::array<float, 128> remapTune {};
        Instrument() { remap.fill (-1); }
        int referenceKey = -1;                                      // onde_reference_key : touche de mesure du niveau
        float loudnessDb = -100.0f;                                 // niveau mesuré (touche de référence, vélocité 100)
        juce::String error;
        bool hasNote (int note) const;
    };

    int noteFromText (const juce::String&);                      // « 60 », « c4 », « f#3 », « eb2 »
    // Lit un fichier SFZ (#define, #include, <control> <global> <master> <group> <region>) ; sans charger les sons.
    std::shared_ptr<Instrument> parse (const juce::File&);
    // Charge les échantillons utilisés (formats WAV, FLAC, OGG, AIFF). shouldStop : interruption.
    void loadSamples (Instrument&, std::function<bool()> shouldStop = nullptr);
    // Niveau (dB RMS) d'une note de référence jouée à la vélocité 100 : sert à amener tous les instruments au même
    // niveau, quelle que soit la façon dont leurs échantillons ont été enregistrés.
    float referenceLoudness (const Instrument&);
}

namespace ondefx
{
    class SamplerPlugin  : public OndeEffect, private juce::AsyncUpdater, private juce::Timer
    {
    public:
        explicit SamplerPlugin (te::PluginCreationInfo);
        ~SamplerPlugin() override;
        static const char* xmlTypeName;
        static const char* getPluginName()           { return "Onde Échantillonneur"; }
        juce::String getName() const override        { return juce::String::fromUTF8 ("Onde Échantillonneur"); }
        juce::String getPluginType() override        { return xmlTypeName; }
        juce::String getShortName (int) override     { return "Sampler"; }
        juce::String getSelectableDescription() override { return getName(); }
        bool isSynth() override                      { return true; }
        bool takesMidiInput() override               { return true; }
        bool takesAudioInput() override              { return false; }
        bool producesAudioWhenNoAudioInput() override { return true; }
        int getNumOutputChannelsGivenInputs (int) override { return 2; }

        void initialise (const te::PluginInitialisationInfo&) override;
        void deinitialise() override {}
        void reset() override;
        void applyToBuffer (const te::PluginRenderContext&) override;

        // Instrument : chemin du fichier SFZ (annulable) ; chargé en arrière-plan.
        void loadInstrument (const juce::File& sfzFile);
        juce::File getInstrumentFile() const;
        std::shared_ptr<const sfz::Instrument> getInstrument() const;
        bool isLoading() const                       { return loading.load(); }
        float loadProgress() const                   { return progress.load(); }
        bool waitUntilLoaded (int timeoutMs);        // tests, rendu
        void startPendingLoad();                     // fil des messages : lance tout de suite un chargement demandé
        void auditionNote (int note, float velocity);
        int getCurrentKeyswitch() const              { return currentSwitch.load(); }

        struct Voice;
    private:
        void handleAsyncUpdate() override;
        void timerCallback() override;
        void valueTreePropertyChanged (juce::ValueTree&, const juce::Identifier&) override;
        void startLoading();
        void noteOn (int note, int velocity);
        void noteOff (int note);
        void startRegion (const sfz::Region&, int key, int note, int velocity, float gainScale, float extraCents);
        void chokeVoice (Voice&);
        void renderVoices (float* l, float* r, int start, int n);

        juce::CachedValue<juce::String> sfzPath;
        double rate = 48000.0;
        mutable juce::CriticalSection instrumentLock;
        std::shared_ptr<sfz::Instrument> instrument, pending;
        std::vector<std::shared_ptr<sfz::Instrument>> retired;     // anciens instruments encore joués par des voix
        void releaseRetired();
        std::atomic<bool> loading { false }, stopLoading { false };
        std::atomic<float> progress { 0.0f };
        std::atomic<float> normGain { 1.0f };                       // niveau commun entre instruments (voir referenceLoudness)
    public:
        static constexpr float referenceLevelDb = -26.0f;
        float getLevelCorrectionDb() const           { return juce::Decibels::gainToDecibels (normGain.load()); }
    private:
        std::thread loader;
        std::vector<std::unique_ptr<Voice>> voices;
        std::array<int, 128> noteVelocity {}, seqCounter {};
        std::array<juce::int64, 128> noteOnClock {};
        juce::int64 clock = 0;                             // échantillons rendus (durée des notes tenues)
        std::array<bool, 128> noteHeld {};
        std::atomic<int> currentSwitch { -1 };
        bool sustainDown = false;
        float pitchBend = 0.0f, lpState[2] {};
        juce::uint32 voiceCounter = 0;
        juce::uint32 currentEvent = 0;
        std::array<float, 128> ccValues {};
        const sfz::Instrument* ccSource = nullptr;
        juce::Random random;
        juce::AbstractFifo auditionFifo { 64 };
        std::array<std::pair<int, float>, 64> auditionQueue {};
        juce::String loadedPath;
    };

    // Avant un rendu (export, rendre définitif) : attend que les instruments enregistrés aient fini de charger leurs
    // échantillons, sinon les notes du début seraient muettes.
    void waitForSamplers (te::Edit&, int timeoutMs = 120000);
    std::unique_ptr<juce::Component> createSamplerEditor (SamplerPlugin&);
    std::function<void()>& openLibrariesHook();          // « Bibliothèques… » (fourni par la fenêtre principale)
    // Dossier des bibliothèques d'Onde (%APPDATA%\Onde\Bibliothèques) et dossiers ajoutés par l'utilisateur.
    juce::File librariesFolder();
    bool& librariesTestMode();                         // tests : dossier séparé
    juce::Array<juce::File> libraryRoots();
    juce::Array<juce::File> findInstruments (const juce::File& root);   // fichiers .sfz d'un dossier (récursif)
}
