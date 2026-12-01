// Onde --ecoute : mesure objective du rendu d'un instrument enregistré (voir SoundCheck.cpp).
#pragma once
#include <JuceHeader.h>

namespace te = tracktion;

namespace soundcheck
{
    int run (te::Engine&, const juce::StringArray& args);
}
