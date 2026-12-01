// Onde --ecoute : écoute objective d'un instrument enregistré (Onde Échantillonneur).
// Rend chaque note ou chaque pièce de batterie dans un fichier WAV et mesure ce qu'une oreille entendrait :
// niveau, durée de la résonance, hauteur juste ou non (en cents), brillance (centre spectral), répartition grave /
// médium / aigu, cohérence gauche-droite (micros en opposition de phase), nombre de zones jouées ensemble.
//   Onde --ecoute "Batterie acoustique" dossier [batterie|notes|toucher|motif]
//   Onde --ecoute chemin\vers\instrument.sfz dossier notes
#include "SoundCheck.h"
#include "EditContext.h"
#include "LibraryPanel.h"
#include "OndeSampler.h"
#include "OndeFx2.h"
#include "Pedalboard.h"

namespace soundcheck
{
    namespace
    {
        constexpr double rate = 48000.0;

        struct Event { int at; juce::MidiMessage msg; };

        juce::AudioBuffer<float> render (ondefx::SamplerPlugin& s, std::vector<Event> events, int total)
        {
            std::sort (events.begin(), events.end(), [] (auto& a, auto& b) { return a.at < b.at; });
            juce::AudioBuffer<float> out (2, total);
            out.clear();
            s.initialise ({ te::TimePosition(), rate, 512 });
            size_t next = 0;
            for (int pos = 0; pos < total; pos += 512)
            {
                const int n = juce::jmin (512, total - pos);
                te::MidiMessageArray midi;
                while (next < events.size() && events[next].at < pos + n)
                {
                    midi.addMidiMessage (events[next].msg, (events[next].at - pos) / rate, {});
                    ++next;
                }
                te::PluginRenderContext rc (&out, pos, n, &midi, 0.0, {}, true, false, true, false);
                s.applyToBuffer (rc);
            }
            return out;
        }

        void writeWav (const juce::AudioBuffer<float>& b, const juce::File& f)
        {
            f.deleteFile();
            juce::WavAudioFormat wav;
            std::unique_ptr<juce::OutputStream> os (f.createOutputStream().release());
            if (os == nullptr) return;
            if (auto* w = wav.createWriterFor (os.get(), rate, 2, 24, {}, 0))
            {
                os.release();
                std::unique_ptr<juce::AudioFormatWriter> writer (w);
                writer->writeFromAudioSampleBuffer (b, 0, b.getNumSamples());
            }
        }

        struct Measure
        {
            float peakDb = -120, rmsDb = -120, decay = 0, centroid = 0, corr = 1, f0 = 0, balance = 0;   // balance : dB, + = plus fort à gauche
            float bands[5] {};             // < 100, 100-500, 500-2k, 2k-6k, > 6k Hz (part de l'énergie, %)
        };

        // Hauteur fondamentale (YIN simplifié) entre 25 et 2500 Hz.
        float pitchOf (const float* x, int n)
        {
            const int maxTau = juce::jmin (n / 2, (int) (rate / 25.0)), minTau = (int) (rate / 2500.0);
            const int w = n - maxTau;
            if (w < 256) return 0;
            std::vector<float> d ((size_t) maxTau + 1, 0.0f);
            for (int tau = 1; tau <= maxTau; ++tau)
            {
                double s = 0;
                for (int i = 0; i < w; ++i) { const float e = x[i] - x[i + tau]; s += e * e; }
                d[(size_t) tau] = (float) s;
            }
            // Différence normalisée cumulée.
            double run = 0;
            std::vector<float> nd ((size_t) maxTau + 1, 1.0f);
            for (int tau = 1; tau <= maxTau; ++tau) { run += d[(size_t) tau]; nd[(size_t) tau] = run > 0 ? (float) (d[(size_t) tau] * tau / run) : 1.0f; }
            int best = -1;
            for (int tau = minTau; tau < maxTau; ++tau)
                if (nd[(size_t) tau] < 0.15f) { while (tau + 1 < maxTau && nd[(size_t) tau + 1] < nd[(size_t) tau]) ++tau; best = tau; break; }
            if (best < 0) { float m = 1e9f; for (int tau = minTau; tau < maxTau; ++tau) if (nd[(size_t) tau] < m) { m = nd[(size_t) tau]; best = tau; } if (m > 0.4f) return 0; }
            // Interpolation parabolique.
            float t = (float) best;
            if (best > 1 && best < maxTau - 1)
            {
                const float a = nd[(size_t) best - 1], b = nd[(size_t) best], c = nd[(size_t) best + 1];
                const float den = a - 2 * b + c;
                if (std::abs (den) > 1e-9f) t += 0.5f * (a - c) / den;
            }
            return (float) (rate / t);
        }

        Measure measure (const juce::AudioBuffer<float>& b, int start, int length, bool pitched)
        {
            Measure m;
            length = juce::jmin (length, b.getNumSamples() - start);
            if (length <= 0) return m;
            const float* L = b.getReadPointer (0) + start;
            const float* R = b.getReadPointer (1) + start;
            float peak = 0; int peakAt = 0;
            double sum = 0, lr = 0, ll = 0, rr = 0;
            for (int i = 0; i < length; ++i)
            {
                const float a = juce::jmax (std::abs (L[i]), std::abs (R[i]));
                if (a > peak) { peak = a; peakAt = i; }
                sum += 0.5 * (L[i] * L[i] + R[i] * R[i]);
                lr += L[i] * R[i]; ll += L[i] * L[i]; rr += R[i] * R[i];
            }
            m.peakDb = juce::Decibels::gainToDecibels (peak, -120.0f);
            // Niveau perçu : RMS sur les 300 premières ms après l'attaque.
            {
                double s2 = 0; const int n = juce::jmin (length - peakAt, (int) (0.3 * rate));
                for (int i = 0; i < n; ++i) s2 += 0.5 * (L[peakAt + i] * L[peakAt + i] + R[peakAt + i] * R[peakAt + i]);
                m.rmsDb = n > 0 ? juce::Decibels::gainToDecibels ((float) std::sqrt (s2 / n), -120.0f) : -120.0f;
            }
            m.corr = (ll > 0 && rr > 0) ? (float) (lr / std::sqrt (ll * rr)) : 1.0f;
            m.balance = (ll > 0 && rr > 0) ? (float) (10.0 * std::log10 (ll / rr)) : 0.0f;
            // Résonance : temps jusqu'à -40 dB sous la crête (fenêtres de 10 ms).
            const int win = (int) (0.01 * rate);
            m.decay = (float) (length - peakAt) / (float) rate;
            for (int p = peakAt; p + win <= length; p += win)
            {
                double s = 0; for (int i = 0; i < win; ++i) s += 0.5 * (L[p + i] * L[p + i] + R[p + i] * R[p + i]);
                if (juce::Decibels::gainToDecibels ((float) std::sqrt (s / win), -120.0f) < m.peakDb - 40.0f) { m.decay = (float) (p - peakAt) / (float) rate; break; }
            }
            // Spectre des 170 premières ms.
            {
                constexpr int order = 13, size = 1 << order;
                juce::dsp::FFT fft (order);
                std::vector<float> data (size * 2, 0.0f);
                const int from = juce::jmax (0, peakAt - 200);
                for (int i = 0; i < size && from + i < length; ++i)
                {
                    const float hann = 0.5f - 0.5f * std::cos (juce::MathConstants<float>::twoPi * i / (size - 1));
                    data[(size_t) i] = 0.5f * (L[from + i] + R[from + i]) * hann;
                }
                fft.performFrequencyOnlyForwardTransform (data.data());
                double tot = 0, wsum = 0, bandE[5] {};
                for (int k = 1; k < size / 2; ++k)
                {
                    const double f = k * rate / size, e = (double) data[(size_t) k] * data[(size_t) k];
                    tot += e; wsum += e * f;
                    bandE[f < 100 ? 0 : f < 500 ? 1 : f < 2000 ? 2 : f < 6000 ? 3 : 4] += e;
                }
                if (tot > 0) { m.centroid = (float) (wsum / tot); for (int k = 0; k < 5; ++k) m.bands[k] = (float) (100.0 * bandE[k] / tot); }
            }
            if (pitched)
            {
                const int from = peakAt + (int) (0.12 * rate), n = juce::jmin (8192, length - from);
                if (n > 2048)
                {
                    std::vector<float> mono ((size_t) n);
                    for (int i = 0; i < n; ++i) mono[(size_t) i] = 0.5f * (L[from + i] + R[from + i]);
                    m.f0 = pitchOf (mono.data(), n);
                }
            }
            return m;
        }

        // Zones qui joueraient ensemble pour une note (sans compter les variations aléatoires ni les alternances).
        int layers (const sfz::Instrument& inst, int note, int vel)
        {
            int n = 0;
            if (inst.remap[(size_t) note] >= 0) note = inst.remap[(size_t) note];
            for (auto& r : inst.regions)
            {
                if (r.silence) continue;
                bool silent = false;
                for (auto& f : r.ccFades)
                {
                    const float x = inst.ccDefaults[(size_t) f.cc];
                    const float t = f.hi > f.lo ? juce::jlimit (0.0f, 1.0f, (x - f.lo) / (f.hi - f.lo)) : (x >= f.hi ? 1.0f : 0.0f);
                    if ((f.in ? t : 1.0f - t) < 0.001f) silent = true;
                }
                if (silent) continue;
                if (r.releaseTrigger || note < r.lokey || note > r.hikey || vel < r.lovel || vel > r.hivel) continue;
                if (r.swLast >= 0 && r.swLast != inst.swDefault) continue;
                if (r.seqLength > 1 && r.seqPosition != 1) continue;
                if (! (0.5f >= r.lorand && 0.5f < r.hirand)) continue;
                bool ok = true;
                for (auto& [cc, lo, hi] : r.ccRanges) if (inst.ccDefaults[(size_t) cc] < lo || inst.ccDefaults[(size_t) cc] > hi) ok = false;
                if (ok) ++n;
            }
            return n;
        }

        const char* gmName (int n)
        {
            static const char* names[] = { "grosse caisse 2", "grosse caisse", "side stick", "caisse claire", "clap", "caisse claire 2", "tom basse 2",
                "charleston fermée", "tom basse", "charleston pédale", "tom bas", "charleston ouverte", "tom médium bas", "tom médium haut", "crash",
                "tom haut", "ride", "china", "cloche de ride", "tambourin", "splash", "cloche", "crash 2", "vibraslap", "ride 2" };
            return n >= 35 && n <= 59 ? names[n - 35] : "";
        }

        juce::String fmt (float v, int dec) { return juce::String (v, dec); }
    }

    // Ampli : une vraie guitare enregistrée (sans effet) jouée à travers Onde Ampli avec plusieurs réglages.
    int runAmp (te::Engine& engine, const juce::StringArray& args)
    {
        const auto dir = juce::File::getCurrentWorkingDirectory().getChildFile (args[2].isEmpty() ? "ecoute-ampli" : args[2].unquoted());
        dir.createDirectory();
        // Réponse des baffles aux fréquences qui comptent pour l'oreille.
        std::printf ("\nBaffles (dB, micro au centre puis au bord)\n%-14s", "");
        const float freqs[] = { 60, 100, 200, 500, 1000, 2000, 3000, 4000, 5000, 6000, 8000, 10000 };
        for (float f : freqs) std::printf ("%7.0f", f);
        std::printf ("\n");
        for (int c = 1; c <= 4; ++c)
            for (float mic : { 0.0f, 1.0f })
            {
                float curve[ondefx::AmpPlugin::cabCurvePoints];
                ondefx::AmpPlugin::makeCabinetIR (c, mic, 0, rate, curve);
                std::printf ("%-11s %s", juce::String::fromUTF8 (ondefx::AmpPlugin::cabNames[c]).toRawUTF8(), mic < 0.5f ? "C" : "B");
                for (float f : freqs)
                {
                    const float pos = std::log (f / 20.0f) / std::log (1000.0f) * (ondefx::AmpPlugin::cabCurvePoints - 1);
                    std::printf ("%7.1f", curve[juce::jlimit (0, ondefx::AmpPlugin::cabCurvePoints - 1, juce::roundToInt (pos))]);
                }
                std::printf ("\n");
            }

        const auto guitar = realinstruments::find (args[1].isNotEmpty() && args[1] != "ampli" ? args[1].unquoted() : U ("Guitare électrique (Emily)"));
        if (guitar == nullptr || ! realinstruments::available (*guitar)) { std::printf ("guitare enregistrée absente\n"); return 2; }
        auto edit = te::Edit::createSingleTrackEdit (engine);
        auto sp = edit->getPluginCache().createNewPlugin (ondefx::SamplerPlugin::xmlTypeName, {});
        auto* s = dynamic_cast<ondefx::SamplerPlugin*> (sp.get());
        s->loadInstrument (realinstruments::fileFor (*guitar));
        juce::MessageManager::getInstance()->runDispatchLoopUntil (20);
        s->waitUntilLoaded (600000);
        // Riff : quintes graves étouffées puis accord tenu et note aiguë (ce qu'on joue en vrai dans un ampli).
        std::vector<Event> ev;
        auto play = [&] (double t, double len, int note, int vel)
        {
            ev.push_back ({ (int) (t * rate), juce::MidiMessage::noteOn (1, note, (juce::uint8) vel) });
            ev.push_back ({ (int) ((t + len) * rate), juce::MidiMessage::noteOff (1, note) });
        };
        for (int k = 0; k < 8; ++k) { play (0.1 + k * 0.18, 0.12, 40, 100); play (0.1 + k * 0.18, 0.12, 47, 100); }
        for (int note : { 40, 47, 52, 56, 59, 64 }) play (1.7, 1.6, note, 95);
        play (3.5, 1.2, 76, 105);
        const auto dry = render (*s, ev, (int) (5.2 * rate));
        writeWav (dry, dir.getChildFile ("guitare-seule.wav"));
        sp = nullptr;

        struct Setting { const char* name; std::vector<std::pair<const char*, float>> values; };
        const std::vector<Setting> settings = {
            { "clair",   { { "model", 0 }, { "gain", 4 }, { "cab", 2 }, { "mic", 0.3f }, { "micType", 1 }, { "room", 28 } } },
            { "crunch",  { { "model", 1 }, { "gain", 6 }, { "cab", 2 }, { "mic", 0.35f }, { "micType", 0 }, { "room", 20 } } },
            { "moderne", { { "model", 3 }, { "gain", 6 }, { "boost", 7 }, { "gate", -58 }, { "cab", 3 }, { "mic", 0.25f }, { "micType", 0 }, { "room", 8 } } },
            { "moderne-bord", { { "model", 3 }, { "gain", 6 }, { "boost", 7 }, { "gate", -58 }, { "cab", 3 }, { "mic", 1.0f }, { "micType", 0 }, { "room", 8 } } },
            { "sans-baffle", { { "model", 3 }, { "gain", 6 }, { "boost", 7 }, { "gate", -58 }, { "cab", 0 } } } };
        std::printf ("\n%-14s %6s %6s %7s   %-28s %s\n", "réglage", "crête", "RMS", "centre", "grave<100|<500|<2k|<6k|aigu %", "au-dessus de 8 kHz");
        for (auto& st : settings)
        {
            auto ap = edit->getPluginCache().createNewPlugin (ondefx::AmpPlugin::xmlTypeName, {});
            auto* amp = dynamic_cast<ondefx::AmpPlugin*> (ap.get());
            for (auto& [id, v] : st.values) amp->setStored (id, v);
            amp->initialise ({ te::TimePosition(), rate, 512 });
            juce::AudioBuffer<float> b (dry);
            for (int pos = 0; pos < b.getNumSamples(); pos += 512)
            {
                te::PluginRenderContext rc (&b, pos, juce::jmin (512, b.getNumSamples() - pos), nullptr, 0.0, {}, true, false, true, false);
                amp->applyToBuffer (rc);
            }
            writeWav (b, dir.getChildFile (juce::String ("ampli-") + st.name + ".wav"));
            // Spectre moyen et part d'énergie au-dessus de 8 kHz (grésillement numérique).
            constexpr int order = 12, size = 1 << order;
            juce::dsp::FFT fft (order);
            std::vector<double> power (size / 2, 0.0);
            std::vector<float> data (size * 2);
            const float* L = b.getReadPointer (0); const float* R = b.getReadPointer (b.getNumChannels() > 1 ? 1 : 0);
            double e = 0;
            for (int i = 0; i < b.getNumSamples(); ++i) e += 0.5 * (L[i] * L[i] + R[i] * R[i]);
            for (int from = 0; from + size <= b.getNumSamples(); from += size / 2)
            {
                std::fill (data.begin(), data.end(), 0.0f);
                for (int i = 0; i < size; ++i) data[(size_t) i] = 0.5f * (L[from + i] + R[from + i]) * (0.5f - 0.5f * std::cos (juce::MathConstants<float>::twoPi * i / (size - 1)));
                fft.performFrequencyOnlyForwardTransform (data.data());
                for (int k = 1; k < size / 2; ++k) power[(size_t) k] += (double) data[(size_t) k] * data[(size_t) k];
            }
            double tot = 0, wsum = 0, bands[5] {}, above8 = 0;
            for (int k = 1; k < size / 2; ++k)
            {
                const double f = k * rate / size;
                tot += power[(size_t) k]; wsum += power[(size_t) k] * f;
                bands[f < 100 ? 0 : f < 500 ? 1 : f < 2000 ? 2 : f < 6000 ? 3 : 4] += power[(size_t) k];
                if (f > 8000) above8 += power[(size_t) k];
            }
            std::printf ("%-14s %6.1f %6.1f %7.0f   %5.1f %5.1f %5.1f %5.1f %5.2f   %6.1f dB\n", st.name,
                         juce::Decibels::gainToDecibels (b.getMagnitude (0, b.getNumSamples()), -120.0f),
                         juce::Decibels::gainToDecibels ((float) std::sqrt (e / b.getNumSamples()), -120.0f), tot > 0 ? wsum / tot : 0.0,
                         100 * bands[0] / tot, 100 * bands[1] / tot, 100 * bands[2] / tot, 100 * bands[3] / tot, 100 * bands[4] / tot,
                         10.0 * std::log10 (above8 / tot + 1e-12));
            ap = nullptr;
        }
        // Repliement (aliasing) : une note aiguë (fa 7, 2794 Hz) saturée ; tout ce qui ne tombe pas sur ses harmoniques
        // est du repliement, le grésillement « numérique ». Moins de -60 dB : inaudible.
        auto aliasDb = [] (const juce::AudioBuffer<float>& b, double f0)
        {
            constexpr int order = 14, size = 1 << order;
            juce::dsp::FFT fft (order);
            std::vector<float> data (size * 2, 0.0f);
            const int from = b.getNumSamples() / 2 - size / 2;
            for (int i = 0; i < size; ++i)
            {
                const double t = juce::MathConstants<double>::twoPi * i / (size - 1);      // Blackman-Harris : fuite à -92 dB
                data[(size_t) i] = b.getSample (0, from + i) * (float) (0.35875 - 0.48829 * std::cos (t) + 0.14128 * std::cos (2 * t) - 0.01168 * std::cos (3 * t));
            }
            fft.performFrequencyOnlyForwardTransform (data.data());
            double harm = 0, other = 0;
            for (int k = 2; k < size / 2; ++k)
            {
                const double f = k * rate / size, e = (double) data[(size_t) k] * data[(size_t) k];
                if (f < 40.0 || f > 18000.0) continue;       // bande audible
                const double h = f / f0;
                if (std::abs (h - std::round (h)) * f0 < 6.0 * rate / size) harm += e; else other += e;
            }
            return harm > 0 ? 10.0 * std::log10 (other / harm + 1e-15) : 0.0;
        };
        juce::AudioBuffer<float> sine (2, (int) rate);
        const double f0 = 2793.83;
        for (int i = 0; i < sine.getNumSamples(); ++i) { const float v = 0.25f * (float) std::sin (juce::MathConstants<double>::twoPi * f0 * i / rate); sine.setSample (0, i, v); sine.setSample (1, i, v); }
        auto through = [&] (te::Plugin& p, const juce::AudioBuffer<float>& in)
        {
            juce::AudioBuffer<float> b (in);
            for (int pos = 0; pos < b.getNumSamples(); pos += 512)
            {
                te::PluginRenderContext rc (&b, pos, juce::jmin (512, b.getNumSamples() - pos), nullptr, 0.0, {}, true, false, true, false);
                p.applyToBuffer (rc);
            }
            return b;
        };
        std::printf ("\nRepliement sur une note aiguë saturée (dB sous les harmoniques, < -60 : inaudible)\n");
        for (auto [type, name] : { std::pair<int, const char*> { ondefx::pedals::overdrive, "overdrive" }, { ondefx::pedals::distortion, "distorsion" }, { ondefx::pedals::fuzz, "fuzz" } })
        {
            auto pp = edit->getPluginCache().createNewPlugin (ondefx::PedalboardPlugin::xmlTypeName, {});
            auto* pb = dynamic_cast<ondefx::PedalboardPlugin*> (pp.get());
            pb->applyPreset ({ { type, { 0.8f, 0.6f, 0.5f, 0.5f } } });
            pb->initialise ({ te::TimePosition(), rate, 512 });
            const auto out = through (*pb, sine);
            writeWav (out, dir.getChildFile (juce::String ("pedale-") + name + ".wav"));
            std::printf ("  pédale %-12s %6.1f dB\n", name, aliasDb (out, f0));
            pp = nullptr;
        }
        // Réverbération à ressort : réponse à une impulsion (durée de décroissance de 60 dB, stabilité), et la guitare.
        {
            auto pp = edit->getPluginCache().createNewPlugin (ondefx::PedalboardPlugin::xmlTypeName, {});
            auto* pb = dynamic_cast<ondefx::PedalboardPlugin*> (pp.get());
            pb->applyPreset ({ { ondefx::pedals::spring, { 0.5f, 0.6f, 1.0f, 0.0f } } });
            pb->initialise ({ te::TimePosition(), rate, 512 });
            juce::AudioBuffer<float> imp (2, (int) (rate * 5)); imp.clear();
            imp.setSample (0, 100, 0.5f); imp.setSample (1, 100, 0.5f);
            const auto out = through (*pb, imp);
            bool finite = true; float peakDb = -200; double t60 = 0;
            const int win = (int) (0.01 * rate);
            std::vector<float> env;
            for (int p = 200; p + win <= out.getNumSamples(); p += win)
            {
                double e = 0; for (int i = 0; i < win; ++i) { const float v = out.getSample (0, p + i); finite = finite && std::isfinite (v); e += v * v; }
                env.push_back (juce::Decibels::gainToDecibels ((float) std::sqrt (e / win), -200.0f));
            }
            for (auto v : env) peakDb = std::max (peakDb, v);
            for (size_t i = 0; i < env.size(); ++i) if (env[i] > peakDb - 60.0f) t60 = (double) (i + 1) * 0.01;
            writeWav (out, dir.getChildFile ("ressort-impulsion.wav"));
            writeWav (through (*pb, dry), dir.getChildFile ("ressort-guitare.wav"));
            std::printf ("  ressort : décroissance de 60 dB en %.2f s (réglage 2,25 s), %s\n", t60, finite ? "stable" : "VALEURS INVALIDES");
            pp = nullptr;
        }
        for (int model = 0; model < 5; ++model)
        {
            auto ap = edit->getPluginCache().createNewPlugin (ondefx::AmpPlugin::xmlTypeName, {});
            auto* amp = dynamic_cast<ondefx::AmpPlugin*> (ap.get());
            amp->setStored ("model", (float) model); amp->setStored ("gain", 8.0f); amp->setStored ("cab", 0.0f);
            amp->initialise ({ te::TimePosition(), rate, 512 });
            std::printf ("  ampli  %-12s %6.1f dB (sans baffle)\n", juce::String::fromUTF8 (ondefx::AmpPlugin::modelNames[model]).toRawUTF8(), aliasDb (through (*amp, sine), f0));
            ap = nullptr;
        }
        std::printf ("fichiers : %s\n", dir.getFullPathName().toRawUTF8());
        std::fflush (stdout);
        EditContext::destroyEdit (edit);
        return 0;
    }

    int run (te::Engine& engine, const juce::StringArray& args)
    {
        if (args[3] == "ampli" || args[1] == "ampli") return runAmp (engine, args);
        const auto what = args[1].unquoted();
        const auto dir = juce::File::getCurrentWorkingDirectory().getChildFile (args[2].isEmpty() ? "ecoute" : args[2].unquoted());
        dir.createDirectory();
        juce::File file;
        bool drums = false;
        if (auto* e = realinstruments::find (what)) { file = realinstruments::fileFor (*e); drums = juce::String::fromUTF8 (e->family) == "Batteries"; }
        else file = juce::File::getCurrentWorkingDirectory().getChildFile (what);
        const auto mode = args[3].isNotEmpty() ? args[3] : (drums ? juce::String ("batterie") : juce::String ("notes"));
        if (! file.existsAsFile()) { std::printf ("instrument introuvable : %s\n", what.toRawUTF8()); return 2; }

        auto edit = te::Edit::createSingleTrackEdit (engine);
        auto plugin = edit->getPluginCache().createNewPlugin (ondefx::SamplerPlugin::xmlTypeName, {});
        auto* s = dynamic_cast<ondefx::SamplerPlugin*> (plugin.get());
        s->loadInstrument (file);
        juce::MessageManager::getInstance()->runDispatchLoopUntil (20);
        s->waitUntilLoaded (600000);
        auto inst = s->getInstrument();
        if (inst == nullptr || inst->regions.empty()) { std::printf ("instrument non chargé\n"); plugin = nullptr; EditContext::destroyEdit (edit); return 2; }
        int lo = 127, hi = 0;
        for (auto& r : inst->regions) if (! r.releaseTrigger) { lo = std::min (lo, r.lokey); hi = std::max (hi, r.hikey); }
        std::printf ("\nÉcoute : %s (%s)\n%d zones, %d échantillons, notes %s à %s, niveau mesuré %.1f dB, correction %+.1f dB\n\n", what.toRawUTF8(), file.getFileName().toRawUTF8(),
                     (int) inst->regions.size(), (int) inst->samples.size(),
                     juce::MidiMessage::getMidiNoteName (lo, true, true, 4).toRawUTF8(), juce::MidiMessage::getMidiNoteName (hi, true, true, 4).toRawUTF8(),
                     inst->loudnessDb, s->getLevelCorrectionDb());

        const int gap = (int) ((mode == "batterie" ? 2.5 : 2.0) * rate);
        std::vector<Event> ev;
        std::vector<std::pair<int, int>> hits;         // (note, vélocité)
        if (mode == "batterie")
        {
            for (int n = 35; n <= 96; ++n) if (inst->hasNote (n)) hits.push_back ({ n, 100 });
        }
        else if (mode == "toucher")
        {
            const int mid = inst->hasNote (60) ? 60 : (lo + hi) / 2;
            for (int v = 8; v <= 127; v += 17) hits.push_back ({ mid, v });
            hits.push_back ({ mid, 127 });
        }
        else if (mode == "motif")
        {
            // Rythme rock à 100 BPM, deux mesures, avec charleston, pour écouter le kit en situation.
            const double beat = 0.6, step = beat / 2;
            int k = 0;
            auto hit = [&] (double t, int note, int vel) { ev.push_back ({ (int) (t * rate), juce::MidiMessage::noteOn (1, note, (juce::uint8) vel) });
                                                           ev.push_back ({ (int) ((t + 0.08) * rate), juce::MidiMessage::noteOff (1, note) }); ++k; };
            for (int bar = 0; bar < 4; ++bar)
                for (int i = 0; i < 8; ++i)
                {
                    const double t = 0.2 + (bar * 8 + i) * step;
                    hit (t, 42, i % 2 == 0 ? 96 : 70);
                    if (i == 0 || i == 4 + (bar % 2) || (i == 5 && bar % 2 == 0)) hit (t, 36, 110);
                    if (i == 2 || i == 6) hit (t, 38, 108);
                }
            hit (0.2 + 32 * step, 49, 115); hit (0.2 + 32 * step, 36, 115);
            const auto b = render (*s, ev, (int) ((0.2 + 32 * step + 3.0) * rate));
            writeWav (b, dir.getChildFile ("motif.wav"));
            // Sur tout le fichier : niveau moyen et spectre moyen (trames successives), pas seulement autour du pic.
            Measure m;
            {
                double e = 0, lr = 0, ll = 0, rr = 0;
                const float* L = b.getReadPointer (0); const float* R = b.getReadPointer (1);
                for (int i = 0; i < b.getNumSamples(); ++i) { e += 0.5 * (L[i] * L[i] + R[i] * R[i]); lr += L[i] * R[i]; ll += L[i] * L[i]; rr += R[i] * R[i]; }
                m.rmsDb = juce::Decibels::gainToDecibels ((float) std::sqrt (e / b.getNumSamples()), -120.0f);
                m.peakDb = juce::Decibels::gainToDecibels (b.getMagnitude (0, b.getNumSamples()), -120.0f);
                m.corr = (float) (lr / std::sqrt (ll * rr + 1e-30));
                constexpr int order = 12, size = 1 << order;
                juce::dsp::FFT fft (order);
                std::vector<double> power (size / 2, 0.0);
                std::vector<float> data (size * 2);
                for (int from = 0; from + size <= b.getNumSamples(); from += size / 2)
                {
                    std::fill (data.begin(), data.end(), 0.0f);
                    for (int i = 0; i < size; ++i) data[(size_t) i] = 0.5f * (L[from + i] + R[from + i]) * (0.5f - 0.5f * std::cos (juce::MathConstants<float>::twoPi * i / (size - 1)));
                    fft.performFrequencyOnlyForwardTransform (data.data());
                    for (int k = 1; k < size / 2; ++k) power[(size_t) k] += (double) data[(size_t) k] * data[(size_t) k];
                }
                double tot = 0, wsum = 0, bandE[5] {};
                for (int k = 1; k < size / 2; ++k)
                {
                    const double f = k * rate / size;
                    tot += power[(size_t) k]; wsum += power[(size_t) k] * f;
                    bandE[f < 100 ? 0 : f < 500 ? 1 : f < 2000 ? 2 : f < 6000 ? 3 : 4] += power[(size_t) k];
                }
                if (tot > 0) { m.centroid = (float) (wsum / tot); for (int k = 0; k < 5; ++k) m.bands[k] = (float) (100.0 * bandE[k] / tot); }
            }
            std::printf ("motif : grave<100|<500|<2k|<6k|aigu %.0f %.0f %.0f %.0f %.0f %%\n", m.bands[0], m.bands[1], m.bands[2], m.bands[3], m.bands[4]);
            std::printf ("motif : crête %.1f dB, RMS %.1f dB, centre spectral %.0f Hz, corrélation G/D %.2f -> %s\n", m.peakDb, m.rmsDb, m.centroid, m.corr,
                         dir.getChildFile ("motif.wav").getFullPathName().toRawUTF8());
            std::fflush (stdout);
            inst.reset(); plugin = nullptr;
            EditContext::destroyEdit (edit);
            return 0;
        }
        else if (mode.startsWith ("touches:"))
        {
            // Touches choisies (« touches:41,43,45 »), mesurées avec leur hauteur.
            for (auto& t : juce::StringArray::fromTokens (mode.fromFirstOccurrenceOf (":", false, false), ",", {}))
                if (inst->hasNote (t.getIntValue())) hits.push_back ({ t.getIntValue(), 100 });
        }
        else
        {
            for (int n = lo; n <= hi; n += (hi - lo > 36 ? 3 : 2)) if (inst->hasNote (n)) hits.push_back ({ n, 90 });
        }
        for (size_t k = 0; k < hits.size(); ++k)
        {
            const int at = (int) k * gap + 2400;
            ev.push_back ({ at, juce::MidiMessage::noteOn (1, hits[k].first, (juce::uint8) hits[k].second) });
            ev.push_back ({ at + (int) ((mode == "batterie" ? 0.1 : 1.0) * rate), juce::MidiMessage::noteOff (1, hits[k].first) });
        }
        const auto b = render (*s, ev, (int) hits.size() * gap + 4800);
        writeWav (b, dir.getChildFile (mode.upToFirstOccurrenceOf (":", false, false) + ".wav"));

        std::printf ("%-26s %4s %6s %6s %6s %7s %5s %5s  %-24s %s\n", "note", "zon", "crête", "RMS", "durée", "centre", "G/D", "bal", "grave<100|<500|<2k|<6k|aigu", mode == "notes" ? "hauteur" : "");
        std::vector<float> rmsList;
        int worstCents = 0;
        float worstBalance = 0;
        for (size_t k = 0; k < hits.size(); ++k)
        {
            const auto [note, vel] = hits[k];
            const bool pitched = mode == "notes" || mode.startsWith ("touches:");
            const auto m = measure (b, (int) k * gap + 2400 - 100, gap - 200, pitched);
            rmsList.push_back (m.rmsDb);
            if (std::abs (m.balance) > std::abs (worstBalance)) worstBalance = m.balance;
            juce::String label = juce::MidiMessage::getMidiNoteName (note, true, true, 4) + " (" + juce::String (note) + ")";
            if (mode == "batterie") label << " " << juce::String::fromUTF8 (gmName (note));
            if (mode == "toucher") label << " v" << vel;
            juce::String pitch;
            if (pitched)
            {
                const float expected = 440.0f * std::pow (2.0f, (note - 69) / 12.0f);
                if (m.f0 > 0)
                {
                    // Rapport à l'octave près (le détecteur peut prendre une harmonique) : écart en cents.
                    float cents = 1200.0f * std::log2 (m.f0 / expected);
                    const float oct = std::round (cents / 1200.0f);
                    cents -= oct * 1200.0f;
                    worstCents = std::max (worstCents, (int) std::abs (cents));
                    pitch << fmt (m.f0, 1) << " Hz, " << (cents >= 0 ? "+" : "") << juce::String (juce::roundToInt (cents)) << " ct" << (oct != 0 ? juce::String (" (octave ") + juce::String ((int) oct) + ")" : juce::String());
                }
                else pitch = "?";
            }
            std::printf ("%-26s %4d %6.1f %6.1f %6.2f %7.0f %5.2f %5.1f  %4.0f %4.0f %4.0f %4.0f %4.0f    %s\n", label.toRawUTF8(), layers (*inst, note, vel), m.peakDb, m.rmsDb, m.decay,
                         m.centroid, m.corr, m.balance, m.bands[0], m.bands[1], m.bands[2], m.bands[3], m.bands[4], pitch.toRawUTF8());
        }
        if (rmsList.size() > 1)
        {
            float mean = 0; for (auto v : rmsList) mean += v; mean /= (float) rmsList.size();
            float jump = 0; for (size_t k = 1; k < rmsList.size(); ++k) jump = std::max (jump, std::abs (rmsList[k] - rmsList[k - 1]));
            std::printf ("\nniveau moyen %.1f dB RMS, plus grand saut entre voisines %.1f dB, plus grand déséquilibre G/D %.1f dB%s\n", mean, jump, worstBalance,
                         mode == "notes" ? (juce::String (", plus grand écart de justesse ") + juce::String (worstCents) + " ct").toRawUTF8() : "");
        }
        std::printf ("fichier : %s\n", dir.getChildFile (mode.upToFirstOccurrenceOf (":", false, false) + ".wav").getFullPathName().toRawUTF8());
        std::fflush (stdout);
        inst.reset(); plugin = nullptr;                    // l'instrument avant le projet qui le porte
        EditContext::destroyEdit (edit);
        return 0;
    }
}
