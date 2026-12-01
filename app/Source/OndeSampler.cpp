#include "OndeSampler.h"
#include "Preferences.h"
#include <set>

//==============================================================================
// Lecture des fichiers SFZ.
namespace sfz
{
    int noteFromText (const juce::String& raw)
    {
        const auto t = raw.trim().toLowerCase();
        if (t.isEmpty()) return -1;
        if (t.containsOnly ("-0123456789")) return t.getIntValue();
        static const int base[7] = { 9, 11, 0, 2, 4, 5, 7 };      // a b c d e f g
        const auto c = t[0];
        if (c < 'a' || c > 'g') return -1;
        int n = base[c - 'a'], i = 1;
        if (t[i] == '#') { ++n; ++i; } else if (t[i] == 'b' && t.length() > 2) { --n; ++i; }
        const int octave = t.substring (i).getIntValue();
        return juce::jlimit (0, 127, (octave + 1) * 12 + n);          // c4 = 60
    }

    bool Instrument::hasNote (int note) const
    {
        if (note >= 0 && note < 128 && remap[(size_t) note] >= 0) note = remap[(size_t) note];
        for (auto& r : regions) if (! r.releaseTrigger && ! r.silence && note >= r.lokey && note <= r.hikey) return true;
        return false;
    }

    namespace
    {
        using Opcodes = std::map<juce::String, juce::String>;

        juce::String stripComments (const juce::String& text)
        {
            juce::String out;
            out.preallocateBytes (text.getNumBytesAsUTF8());
            auto p = text.getCharPointer();
            while (! p.isEmpty())
            {
                if (*p == '/' && p[1] == '/') { while (! p.isEmpty() && *p != '\n') ++p; continue; }
                if (*p == '/' && p[1] == '*') { p += 2; while (! p.isEmpty() && ! (*p == '*' && p[1] == '/')) ++p; if (! p.isEmpty()) p += 2; continue; }
                out << juce::String::charToString (*p);
                ++p;
            }
            return out;
        }

        // Texte complet : #include remplacés, #define appliqués.
        juce::String preprocess (const juce::File& file, std::map<juce::String, juce::String>& defines, const juce::File& root, int depth = 0)
        {
            if (depth > 16 || ! file.existsAsFile()) return {};
            juce::String result;
            for (auto line : juce::StringArray::fromLines (stripComments (file.loadFileAsString())))
            {
                const auto trimmed = line.trim();
                if (trimmed.startsWith ("#define"))
                {
                    const auto rest = trimmed.substring (7).trim();
                    defines[rest.upToFirstOccurrenceOf (" ", false, false).trim()] = rest.fromFirstOccurrenceOf (" ", false, false).trim();
                    continue;
                }
                // Variables $NOM : les plus longues d'abord ($VEL10 avant $VEL1), avec les valeurs du moment.
                auto substitute = [&defines] (juce::String s)
                {
                    if (! s.containsChar ('$')) return s;
                    std::vector<std::pair<juce::String, juce::String>> list (defines.begin(), defines.end());
                    std::sort (list.begin(), list.end(), [] (auto& a, auto& b) { return a.first.length() > b.first.length(); });
                    for (auto& [k, v] : list) s = s.replace (k, v);
                    return s;
                };
                // #include peut se trouver n'importe où sur la ligne (« <group> #include "vel.txt" lovel=1 … »).
                while (line.contains ("#include"))
                {
                    result << substitute (line.upToFirstOccurrenceOf ("#include", false, false)) << "\n";
                    const auto after = line.fromFirstOccurrenceOf ("#include", false, false);
                    const auto name = after.fromFirstOccurrenceOf ("\"", false, false).upToFirstOccurrenceOf ("\"", false, false);
                    // Chemins relatifs au dossier du fichier principal (règle SFZ), sinon au fichier qui inclut.
                    auto inc = root.getChildFile (name.replaceCharacter ('\\', '/'));
                    if (! inc.existsAsFile()) inc = file.getParentDirectory().getChildFile (name.replaceCharacter ('\\', '/'));
                    result << preprocess (inc, defines, root, depth + 1) << "\n";
                    line = after.fromFirstOccurrenceOf ("\"", false, false).fromFirstOccurrenceOf ("\"", false, false);
                }
                result << substitute (line) << "\n";
            }
            return result;
        }

        float num (const Opcodes& o, const char* key, float def)
        {
            auto it = o.find (key);
            return it != o.end() ? it->second.getFloatValue() : def;
        }
        int key (const Opcodes& o, const char* k, int def)
        {
            auto it = o.find (k);
            if (it == o.end()) return def;
            const int n = noteFromText (it->second);
            return n >= 0 ? n : def;
        }
        bool has (const Opcodes& o, const char* k) { return o.find (k) != o.end(); }
    }

    std::shared_ptr<Instrument> parse (const juce::File& file)
    {
        auto inst = std::make_shared<Instrument>();
        inst->file = file;
        inst->name = file.getFileNameWithoutExtension();
        if (! file.existsAsFile()) { inst->error = juce::String::fromUTF8 ("fichier introuvable : ") + file.getFullPathName(); return inst; }
        std::map<juce::String, juce::String> defines;
        const auto text = preprocess (file, defines, file.getParentDirectory());

        Opcodes control, global, master, group, region;
        enum class Level { none, control, global, master, group, region } level = Level::none;
        juce::File defaultPath = file.getParentDirectory();
        int noteOffset = 0;

        auto flushRegion = [&]
        {
            if (level != Level::region) return;
            Opcodes o = global;
            for (auto& [k, v] : master) o[k] = v;
            for (auto& [k, v] : group) o[k] = v;
            for (auto& [k, v] : region) o[k] = v;
            auto it = o.find ("sample");
            if (it == o.end() || it->second.isEmpty()) { region.clear(); return; }
            Region r;
            if (it->second.trim().equalsIgnoreCase ("*silence")) r.silence = true;            // étouffe sans rien jouer
            else if (it->second.startsWithChar ('*')) { region.clear(); return; }              // *sine… : non géré
            else r.sample = defaultPath.getChildFile (it->second.trim().replaceCharacter ('\\', '/'));
            // Zones déclenchées par un contrôleur (bruit de pédale : on_loccN) : pas jouées par les notes.
            for (auto& [k, v] : o) if (k.startsWith ("on_locc") || k.startsWith ("on_hicc")) { region.clear(); return; }
            if (has (o, "key")) { r.lokey = r.hikey = r.keycenter = key (o, "key", 60); }
            r.lokey = key (o, "lokey", r.lokey); r.hikey = key (o, "hikey", r.hikey);
            r.keycenter = key (o, "pitch_keycenter", has (o, "key") ? r.keycenter : 60);
            r.lokey = juce::jlimit (0, 127, r.lokey + noteOffset); r.hikey = juce::jlimit (0, 127, r.hikey + noteOffset);
            r.keycenter += noteOffset;
            r.lovel = (int) num (o, "lovel", 1); r.hivel = (int) num (o, "hivel", 127);
            r.transpose = (int) num (o, "transpose", 0);
            r.tune = num (o, "tune", 0) + num (o, "pitch", 0);
            // Réglages pilotés par contrôleur (« ampeg_sustain_oncc103=100 ») : évalués avec la valeur de départ du
            // contrôleur (set_ccN), comme les bibliothèques le prévoient à l'ouverture.
            // Courbes de contrôleur prédéfinies (SFZ) : 0 linéaire, 1 bipolaire (-1..1, centre = 0), 2 inversée,
            // 3 bipolaire inversée, 4 carré, 5 racine, 6 racine inversée.
            auto curve = [] (int index, float x)
            {
                switch (index)
                {
                    case 1: return 2.0f * x - 1.0f;
                    case 2: return 1.0f - x;
                    case 3: return 1.0f - 2.0f * x;
                    case 4: return x * x;
                    case 5: return std::sqrt (x);
                    case 6: return std::sqrt (1.0f - x);
                    default: return x;
                }
            };
            // Contributions des contrôleurs à un réglage : « base_onccN », « base_ccN » et « baseccN » (ancienne forme),
            // évaluées avec la valeur de départ du contrôleur (set_ccN), comme à l'ouverture de la bibliothèque.
            auto ccTerms = [&] (const juce::String& base, std::function<void (float amount, float shaped)> use)
            {
                for (auto& [k, val] : o)
                {
                    juce::String rest;
                    if (k.startsWith (base + "_oncc")) rest = k.substring (base.length() + 5);
                    else if (k.startsWith (base + "_cc")) rest = k.substring (base.length() + 3);
                    else if (k.startsWith (base + "cc")) rest = k.substring (base.length() + 2);
                    else continue;
                    if (rest.isEmpty() || ! rest.containsOnly ("0123456789")) continue;
                    const int n = juce::jlimit (0, 127, rest.getIntValue());
                    const int c = (int) num (o, (base + "_curvecc" + rest).toRawUTF8(), 0);
                    use (val.getFloatValue(), curve (c, inst->ccDefaults[(size_t) n] / 127.0f));
                }
            };
            auto withCc = [&] (const char* base, float def)
            {
                float v = num (o, base, def);
                ccTerms (base, [&v] (float amount, float shaped) { v += amount * shaped; });
                return v;
            };
            r.volume = withCc ("volume", 0) + withCc ("gain", 0);
            {
                float amp = num (o, "amplitude", 100.0f) / 100.0f;
                ccTerms ("amplitude", [&amp] (float amount, float shaped) { amp *= amount / 100.0f * shaped; });
                r.volume += juce::Decibels::gainToDecibels (juce::jmax (0.0001f, amp));
            }
            r.tune += withCc ("tune", 0) - num (o, "tune", 0);
            r.pan = num (o, "pan", 0);
            r.ampVeltrack = num (o, "amp_veltrack", 100);
            r.pitchKeytrack = num (o, "pitch_keytrack", 100);
            r.delay = juce::jmax (0.0f, num (o, "delay", 0));
            for (auto& [k, v] : o) if (k.startsWith ("amp_velcurve_")) r.velCurve.push_back ({ k.substring (13).getIntValue(), v.getFloatValue() });
            std::sort (r.velCurve.begin(), r.velCurve.end());
            {
                std::map<int, std::pair<float, float>> cc;
                for (auto& [k, v] : o)
                {
                    if (k.startsWith ("locc") && k.substring (4).containsOnly ("0123456789")) cc[k.substring (4).getIntValue()].first = v.getFloatValue();
                    if (k.startsWith ("hicc") && k.substring (4).containsOnly ("0123456789")) { auto& e = cc[k.substring (4).getIntValue()]; e.second = v.getFloatValue(); }
                }
                for (auto& [n, range] : cc)
                {
                    const bool hasHi = o.count ("hicc" + juce::String (n)) > 0;
                    if (n >= 0 && n < 128) r.ccRanges.push_back ({ n, range.first, hasHi ? range.second : 127.0f });
                }
            }
            r.seqLength = juce::jmax (1, (int) num (o, "seq_length", 1));
            r.seqPosition = juce::jmax (1, (int) num (o, "seq_position", 1));
            r.lorand = num (o, "lorand", 0); r.hirand = num (o, "hirand", 1);
            r.group = (int) num (o, "group", 0); r.offBy = (int) num (o, "off_by", 0);
            {
                const auto mode = o.count ("off_mode") ? o["off_mode"].trim().toLowerCase() : juce::String();
                if (has (o, "off_time")) { r.offMode = 2; r.offTime = juce::jmax (0.001f, num (o, "off_time", 0.006f)); }
                else if (mode == "normal") r.offMode = 1;
            }
            r.notePolyphony = juce::jmax (0, (int) num (o, "note_polyphony", 0));
            r.polyphony = juce::jmax (0, (int) num (o, "polyphony", 0));
            r.rtDecay = juce::jmax (0.0f, num (o, "rt_decay", 0));
            r.ampRandom = juce::jmax (0.0f, num (o, "amp_random", 0));
            r.offsetRandom = juce::jmax (0, (int) num (o, "offset_random", 0));
            {
                // Fondus enchaînés par contrôleur (valeurs par défaut de la norme : entrée 0-0, sortie 127-127).
                std::map<int, std::array<float, 4>> fades;      // cc -> in lo, in hi, out lo, out hi (-1 : absent)
                for (auto& [k, v] : o)
                {
                    int slot = -1; juce::String rest;
                    if (k.startsWith ("xfin_locc")) { slot = 0; rest = k.substring (9); }
                    else if (k.startsWith ("xfin_hicc")) { slot = 1; rest = k.substring (9); }
                    else if (k.startsWith ("xfout_locc")) { slot = 2; rest = k.substring (10); }
                    else if (k.startsWith ("xfout_hicc")) { slot = 3; rest = k.substring (10); }
                    if (slot < 0 || rest.isEmpty() || ! rest.containsOnly ("0123456789")) continue;
                    auto f = fades.try_emplace (rest.getIntValue(), std::array<float, 4> { -1, -1, -1, -1 }).first;
                    f->second[(size_t) slot] = v.getFloatValue();
                }
                for (auto& [cc, f] : fades)
                {
                    if (cc < 0 || cc > 127) continue;
                    if (f[0] >= 0 || f[1] >= 0) r.ccFades.push_back ({ cc, juce::jmax (0.0f, f[0]), juce::jmax (0.0f, f[1]), true });
                    if (f[2] >= 0 || f[3] >= 0) r.ccFades.push_back ({ cc, f[2] >= 0 ? f[2] : 127.0f, f[3] >= 0 ? f[3] : 127.0f, false });
                }
                const char* velKeys[4] = { "xfin_lovel", "xfin_hivel", "xfout_lovel", "xfout_hivel" };
                for (int k = 0; k < 4; ++k) if (has (o, velKeys[k])) r.xfVel[k] = num (o, velKeys[k], 0);
            }
            r.attack = juce::jmax (0.0005f, withCc ("ampeg_attack", 0.001f));
            r.hold = withCc ("ampeg_hold", 0);
            r.decay = withCc ("ampeg_decay", 0);
            r.sustain = juce::jlimit (0.0f, 100.0f, withCc ("ampeg_sustain", 100));
            r.release = juce::jmax (0.005f, withCc ("ampeg_release", 0.05f));
            r.pan = juce::jlimit (-100.0f, 100.0f, withCc ("pan", 0));
            const auto trigger = o.count ("trigger") ? o["trigger"].trim().toLowerCase() : juce::String ("attack");
            r.releaseTrigger = trigger == "release" || trigger == "release_key";
            r.trigger = trigger == "first" ? 2 : trigger == "legato" ? 3 : r.releaseTrigger ? 1 : 0;
            const auto loopMode = o.count ("loop_mode") ? o["loop_mode"] : (o.count ("loopmode") ? o["loopmode"] : juce::String());
            r.oneShot = loopMode == "one_shot";
            r.loop = loopMode == "loop_continuous" || loopMode == "loop_sustain";
            r.offset = (juce::int64) num (o, "offset", 0);
            r.end = o.count ("end") ? (juce::int64) num (o, "end", -1) : -1;
            r.loopStart = (juce::int64) (o.count ("loop_start") ? num (o, "loop_start", 0) : num (o, "loopstart", 0));
            r.loopEnd = (juce::int64) (o.count ("loop_end") ? num (o, "loop_end", -1) : num (o, "loopend", -1));
            if (has (o, "sw_last")) r.swLast = key (o, "sw_last", -1);
            if (has (o, "sw_lokey")) r.swLokey = key (o, "sw_lokey", -1);
            if (has (o, "sw_hikey")) r.swHikey = key (o, "sw_hikey", -1);
            if (r.swLast >= 0 && o.count ("sw_label")) inst->keyswitchNames[(size_t) juce::jlimit (0, 127, r.swLast)] = o["sw_label"].trim();
            if (r.swLokey >= 0) { inst->swLo = inst->swLo < 0 ? r.swLokey : juce::jmin (inst->swLo, r.swLokey); inst->swHi = juce::jmax (inst->swHi, r.swHikey); }
            if (has (o, "sw_default")) inst->swDefault = key (o, "sw_default", -1);
            if (r.lokey <= r.hikey) inst->regions.push_back (r);
            region.clear();
        };

        // Découpage : en-têtes <x> et paires clé=valeur (une valeur peut contenir des espaces : « sample=Violin A4.wav »).
        // Lecture octet par octet du texte UTF-8 (temps proportionnel à la taille, même pour des milliers de zones).
        const std::string bytes = text.toStdString();
        const auto sub = [&bytes] (size_t a, size_t b) { return juce::String::fromUTF8 (bytes.data() + a, (int) (b - a)); };
        const auto isSpace = [] (char ch) { return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n'; };
        const auto isWord = [] (char ch) { return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_'; };
        size_t i = 0;
        const size_t len = bytes.size();
        while (i < len)
        {
            const char c = bytes[i];
            if (c == '<')
            {
                const auto close = bytes.find ('>', i);
                if (close == std::string::npos) break;
                const auto header = sub (i + 1, close).trim().toLowerCase();
                flushRegion();
                if (header == "control") { level = Level::control; control.clear(); }
                else if (header == "global") { level = Level::global; global.clear(); master.clear(); group.clear(); }
                else if (header == "master") { level = Level::master; master.clear(); group.clear(); }
                else if (header == "group") { level = Level::group; group.clear(); }
                else if (header == "region") { level = Level::region; region.clear(); }
                else level = Level::none;
                i = close + 1;
                continue;
            }
            if (isSpace (c)) { ++i; continue; }
            // Nom de l'opcode : jusqu'au « = » (un mot isolé sans « = » est ignoré).
            size_t eq = i;
            while (eq < len && bytes[eq] != '=' && ! isSpace (bytes[eq]) && bytes[eq] != '<') ++eq;
            if (eq >= len || bytes[eq] != '=') { i = eq; continue; }
            const auto name = sub (i, eq).trim();
            // Fin de la valeur : avant le prochain « mot= », un « < » ou la fin de ligne.
            size_t j = eq + 1, valueEnd = len;
            while (j < len)
            {
                const char ch = bytes[j];
                if (ch == '<' || ch == '\n' || ch == '\r') { valueEnd = j; break; }
                if (ch == ' ' || ch == '\t')
                {
                    size_t k = j; while (k < len && (bytes[k] == ' ' || bytes[k] == '\t')) ++k;
                    size_t m = k; while (m < len && isWord (bytes[m])) ++m;
                    if (m > k && m < len && bytes[m] == '=') { valueEnd = j; break; }
                    j = k;
                    continue;
                }
                ++j;
            }
            const auto value = sub (eq + 1, valueEnd).trim();
            Opcodes* target = level == Level::control ? &control : level == Level::global ? &global : level == Level::master ? &master
                            : level == Level::group ? &group : level == Level::region ? &region : nullptr;
            if (target != nullptr) (*target)[name.toLowerCase()] = value;
            if (level == Level::control && name == "default_path")
            {
                // Variable non définie (« $sample_dir ») : retirée ; les échantillons manquants sont cherchés dans la bibliothèque.
                auto p = value.replaceCharacter ('\\', '/');
                while (p.containsChar ('$'))
                {
                    const int a = p.indexOfChar ('$');
                    int b = a + 1;
                    while (b < p.length() && (juce::CharacterFunctions::isLetterOrDigit (p[b]) || p[b] == '_')) ++b;
                    p = p.substring (0, a) + p.substring (b);
                }
                defaultPath = file.getParentDirectory().getChildFile (p.trimCharactersAtStart ("/"));
            }
            if (level == Level::control && name == "note_offset") noteOffset = value.getIntValue();
            if (level == Level::control && name.startsWith ("onde_remap_")) { const int n = name.substring (11).getIntValue(); if (n >= 0 && n < 128) inst->remap[(size_t) n] = juce::jlimit (0, 127, noteFromText (value)); }
            if (level == Level::control && name == "onde_reference_key") inst->referenceKey = noteFromText (value);
            if (level == Level::control && name.startsWith ("onde_retune_")) { const int n = name.substring (12).getIntValue(); if (n >= 0 && n < 128) inst->remapTune[(size_t) n] = value.getFloatValue(); }
            if (level == Level::control && name.startsWith ("set_hdcc")) { const int n = name.substring (8).getIntValue(); if (n >= 0 && n < 128) inst->ccDefaults[(size_t) n] = value.getFloatValue() * 127.0f; }
            if (level == Level::control && name.startsWith ("set_cc")) { const int n = name.substring (6).getIntValue(); if (n >= 0 && n < 128) inst->ccDefaults[(size_t) n] = value.getFloatValue(); }
            i = valueEnd;
        }
        flushRegion();
        if (inst->regions.empty()) inst->error = juce::String::fromUTF8 ("aucune zone jouable dans ce fichier");
        for (int k = 0; k < 128; ++k) if (inst->keyswitchNames[(size_t) k].isNotEmpty()) inst->articulations.add (inst->keyswitchNames[(size_t) k]);
        if (inst->swDefault < 0)
            for (auto& r : inst->regions) if (r.swLast >= 0) { inst->swDefault = r.swLast; break; }
        return inst;
    }

    void loadSamples (Instrument& inst, std::function<bool()> shouldStop)
    {
        juce::AudioFormatManager fm;
        fm.registerBasicFormats();
        std::map<juce::String, std::shared_ptr<Sample>> cache;
        int missing = 0;
        // Échantillon introuvable au chemin indiqué (variable non définie, dossier déplacé…) : cherché par son nom dans
        // la bibliothèque, en préférant le même sous-dossier (« acoustic/db2_vl1_rr1_1.wav »).
        std::map<juce::String, juce::Array<juce::File>> index;
        bool indexed = false;
        std::map<juce::String, juce::File> resolved;
        auto locate = [&] (const juce::File& wanted) -> juce::File
        {
            const auto key = wanted.getFullPathName();
            if (auto it = resolved.find (key); it != resolved.end()) return it->second;
            if (! indexed)
            {
                indexed = true;
                const auto root = inst.file.getParentDirectory().getParentDirectory();
                for (const auto& e : juce::RangedDirectoryIterator (root, true, "*.wav;*.flac;*.ogg;*.aif;*.aiff", juce::File::findFiles))
                    index[e.getFile().getFileName().toLowerCase()].add (e.getFile());
            }
            juce::File found;
            if (auto it = index.find (wanted.getFileName().toLowerCase()); it != index.end())
            {
                const auto tail = (wanted.getParentDirectory().getFileName() + "/" + wanted.getFileName()).toLowerCase();
                found = it->second.getFirst();
                for (auto& f : it->second)
                    if (f.getFullPathName().replaceCharacter ('\\', '/').toLowerCase().endsWith (tail)) { found = f; break; }
            }
            resolved[key] = found;
            return found;
        };
        for (auto& r : inst.regions)
        {
            if (shouldStop && shouldStop()) return;
            if (r.silence) continue;
            if (! r.sample.existsAsFile()) if (auto f = locate (r.sample); f.existsAsFile()) r.sample = f;
            const auto path = r.sample.getFullPathName();
            if (cache.count (path)) continue;
            auto s = std::make_shared<Sample>();
            if (auto reader = std::unique_ptr<juce::AudioFormatReader> (fm.createReaderFor (r.sample)))
            {
                const int n = (int) juce::jmin<juce::int64> (reader->lengthInSamples, 48000 * 60 * 3);
                s->data.setSize ((int) juce::jmin (2u, reader->numChannels), n);
                reader->read (&s->data, 0, n, 0, true, s->data.getNumChannels() > 1);
                s->rate = reader->sampleRate;
                // Boucle inscrite dans le fichier (WAV « smpl ») quand le SFZ n'en donne pas.
                (void) reader->metadataValues;
            }
            else ++missing;
            cache[path] = s;
        }
        inst.samples = std::move (cache);
        if (missing > 0 && inst.error.isEmpty()) inst.error = juce::String (missing) + juce::String::fromUTF8 (" échantillon(s) introuvable(s)");
        inst.loudnessDb = referenceLoudness (inst);
    }

    float referenceLoudness (const Instrument& inst)
    {
        // Touche de référence : celle que la bibliothèque indique (onde_reference_key), sinon le do central, sinon le
        // milieu de la tessiture ; vélocité 100, réglages de départ (contrôleurs, articulation).
        int lo = 127, hi = 0;
        for (auto& r : inst.regions) if (! r.releaseTrigger && ! r.silence) { lo = std::min (lo, r.lokey); hi = std::max (hi, r.hikey); }
        if (lo > hi) return -100.0f;
        int key = inst.referenceKey >= 0 ? inst.referenceKey : (inst.hasNote (60) ? 60 : (lo + hi) / 2);
        for (int d = 0; d < 24 && ! inst.hasNote (key); ++d) key += (d % 2 ? d : -d);
        const int vel = 100;
        double energy = 0;
        for (auto& r : inst.regions)
        {
            if (r.releaseTrigger || r.silence || key < r.lokey || key > r.hikey || vel < r.lovel || vel > r.hivel) continue;
            if (r.swLast >= 0 && r.swLast != inst.swDefault) continue;
            if (r.seqLength > 1 && r.seqPosition != 1) continue;
            if (! (0.5f >= r.lorand && 0.5f < r.hirand)) continue;
            bool ok = true;
            float fade = 1.0f;
            for (auto& [cc, l, h] : r.ccRanges) if (inst.ccDefaults[(size_t) cc] < l || inst.ccDefaults[(size_t) cc] > h) ok = false;
            for (auto& f : r.ccFades)
            {
                const float x = inst.ccDefaults[(size_t) f.cc];
                float t = f.hi > f.lo ? juce::jlimit (0.0f, 1.0f, (x - f.lo) / (f.hi - f.lo)) : (x >= f.hi ? 1.0f : 0.0f);
                fade *= std::sqrt (f.in ? t : 1.0f - t);
            }
            if (! ok || fade < 0.001f) continue;
            auto it = inst.samples.find (r.sample.getFullPathName());
            if (it == inst.samples.end()) continue;
            const auto& data = it->second->data;
            const int len = data.getNumSamples();
            if (len == 0) continue;
            int peakAt = 0; float peak = 0;
            for (int c = 0; c < data.getNumChannels(); ++c)
                for (int i = 0; i < len; ++i) if (std::abs (data.getSample (c, i)) > peak) { peak = std::abs (data.getSample (c, i)); peakAt = i; }
            const int n = juce::jmin (len - peakAt, (int) (it->second->rate * 0.4));
            double e = 0;
            for (int c = 0; c < data.getNumChannels(); ++c) for (int i = 0; i < n; ++i) e += data.getSample (c, peakAt + i) * data.getSample (c, peakAt + i);
            e /= juce::jmax (1, n * data.getNumChannels());
            const float v = vel / 127.0f, vt = r.ampVeltrack / 100.0f;
            float velGain = (1.0f - vt) + vt * v * v;
            if (! r.velCurve.empty())
            {
                std::vector<std::pair<int, float>> pts = r.velCurve;
                if (pts.front().first > 0) pts.insert (pts.begin(), { 0, 0.0f });
                if (pts.back().first < 127) pts.push_back ({ 127, 1.0f });
                for (size_t k = 1; k < pts.size(); ++k)
                    if (vel <= pts[k].first) { const float f = (float) (vel - pts[k - 1].first) / (float) juce::jmax (1, pts[k].first - pts[k - 1].first); velGain = juce::jmap (f, pts[k - 1].second, pts[k].second); break; }
            }
            const double g = juce::Decibels::decibelsToGain (r.volume) * velGain * fade;
            energy += e * g * g;
        }
        return energy > 0 ? (float) (10.0 * std::log10 (energy)) : -100.0f;
    }
}

//==============================================================================
namespace ondefx
{
    bool& librariesTestMode() { static bool b = false; return b; }

    juce::File librariesFolder()
    {
        return juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory).getChildFile ("Onde")
                   .getChildFile (juce::String::fromUTF8 (librariesTestMode() ? "Bibliothèques-tests" : "Bibliothèques"));
    }

    juce::Array<juce::File> libraryRoots()
    {
        juce::Array<juce::File> roots { librariesFolder() };
        for (auto& p : juce::StringArray::fromLines (prefs::file().getValue ("libraryFolders")))
            if (p.isNotEmpty() && juce::File (p).isDirectory()) roots.addIfNotAlreadyThere (juce::File (p));
        return roots;
    }

    juce::Array<juce::File> findInstruments (const juce::File& root)
    {
        juce::Array<juce::File> list;
        if (root.isDirectory())
            for (const auto& e : juce::RangedDirectoryIterator (root, true, "*.sfz", juce::File::findFiles))
                list.add (e.getFile());
        // Les fichiers inclus par d'autres (cartes de notes, réglages communs) ne sont pas des instruments à part.
        std::set<juce::String> included;
        for (auto& f : list)
        {
            const auto text = f.loadFileAsString();
            for (int at = text.indexOf ("#include"); at >= 0; at = text.indexOf (at + 8, "#include"))
            {
                const auto name = text.substring (at + 8).fromFirstOccurrenceOf ("\"", false, false).upToFirstOccurrenceOf ("\"", false, false).replaceCharacter ('\\', '/');
                if (name.isEmpty()) continue;
                for (auto dir = f.getParentDirectory(); dir.isAChildOf (root) || dir == root; dir = dir.getParentDirectory())   // chemin relatif au fichier principal
                {
                    included.insert (dir.getChildFile (name).getFullPathName().toLowerCase());
                    if (dir == root) break;
                }
            }
        }
        list.removeIf ([&included] (const juce::File& f) { return included.count (f.getFullPathName().toLowerCase()) > 0; });
        // Bibliothèque avec des programmes principaux (section <control>) : seuls ceux-là sont proposés ; les autres
        // fichiers sont des morceaux (cartes de notes, couches) qu'ils assemblent.
        juce::Array<juce::File> programs;
        for (auto& f : list) if (f.loadFileAsString().containsIgnoreCase ("<control>")) programs.add (f);
        if (! programs.isEmpty()) list = programs;
        std::sort (list.begin(), list.end(), [] (const juce::File& a, const juce::File& b) { return a.getFullPathName().compareNatural (b.getFullPathName()) < 0; });
        return list;
    }

    //==========================================================================
    struct SamplerPlugin::Voice
    {
        const sfz::Region* region = nullptr;
        std::shared_ptr<sfz::Sample> sample;
        std::shared_ptr<sfz::Instrument> owner;          // garde l'instrument (et ses zones) en vie tant que la voix sonne
        int note = -1;
        bool active = false, held = false, releasing = false;
        double pos = 0, inc = 1;
        float gainL = 1, gainR = 1, env = 0, envTarget = 1;
        int stage = 0;                                   // 0 attaque, 1 maintien, 2 décroissance, 3 tenue, 4 relâchement
        float attackInc = 1, decayCoef = 0, sustain = 1, releaseCoef = 0.99f, holdLeft = 0;
        juce::uint32 age = 0, event = 0;
        int delayLeft = 0;
    };

    const char* SamplerPlugin::xmlTypeName = "ondeSampler";

    SamplerPlugin::SamplerPlugin (te::PluginCreationInfo info) : OndeEffect (info)
    {
        sfzPath.referTo (state, "sfz", getUndoManager(), {});
        declare ("volume", "Volume", { -30.0f, 12.0f }, 0.0f, [] (float v) { return (v > 0 ? "+" : "") + juce::String (v, 1) + " dB"; });
        declare ("release", juce::String::fromUTF8 ("Relâchement"), { 0.1f, 4.0f }, 1.0f, [] (float v) { return juce::String (v, 2) + "x"; });
        declare ("attack", "Attaque", { 0.0f, 1.0f }, 0.0f, [] (float v) { return v < 0.005f ? juce::String::fromUTF8 ("naturelle") : juce::String (juce::roundToInt (v * 1000)) + " ms"; });
        declare ("tone", juce::String::fromUTF8 ("Brillance"), { 0.0f, 1.0f }, 1.0f, [] (float v) { return juce::String (juce::roundToInt (v * 100)) + " %"; });
        declare ("velsens", juce::String::fromUTF8 ("Sensibilité au toucher"), { 0.0f, 1.0f }, 1.0f, [] (float v) { return juce::String (juce::roundToInt (v * 100)) + " %"; });
        declare ("tune", "Accord", { -100.0f, 100.0f }, 0.0f, [] (float v) { return juce::String (juce::roundToInt (v)) + " ct"; });
        declare ("width", juce::String::fromUTF8 ("Largeur stéréo"), { 0.0f, 1.5f }, 1.0f, [] (float v) { return juce::String (juce::roundToInt (v * 100)) + " %"; });
        for (int i = 0; i < 256; ++i) voices.push_back (std::make_unique<Voice>());   // batterie multi-micros : beaucoup de voix
        startLoading();
        startTimer (2000);                                 // libère les anciens instruments que plus aucune voix ne joue
    }

    SamplerPlugin::~SamplerPlugin()
    {
        stopTimer();
        cancelPendingUpdate();
        stopLoading = true;
        if (loader.joinable()) loader.join();
    }

    juce::File SamplerPlugin::getInstrumentFile() const
    {
        const auto p = sfzPath.get();
        if (p.isEmpty()) return {};
        if (juce::File::isAbsolutePath (p)) return juce::File (p);
        return librariesFolder().getChildFile (p);            // chemin relatif au dossier des bibliothèques (projet portable)
    }

    std::shared_ptr<const sfz::Instrument> SamplerPlugin::getInstrument() const
    {
        const juce::ScopedLock sl (instrumentLock);
        return instrument;
    }

    void SamplerPlugin::loadInstrument (const juce::File& f)
    {
        const auto root = librariesFolder();
        sfzPath = f.isAChildOf (root) ? f.getRelativePathFrom (root) : f.getFullPathName();
    }

    void SamplerPlugin::valueTreePropertyChanged (juce::ValueTree& v, const juce::Identifier& i)
    {
        OndeEffect::valueTreePropertyChanged (v, i);
        if (v == state && i.toString() == "sfz") triggerAsyncUpdate();
    }

    void SamplerPlugin::handleAsyncUpdate() { startLoading(); }

    void SamplerPlugin::timerCallback() { releaseRetired(); }

    void SamplerPlugin::releaseRetired()
    {
        const juce::ScopedLock sl (instrumentLock);
        retired.erase (std::remove_if (retired.begin(), retired.end(), [] (auto& p) { return p.use_count() <= 1; }), retired.end());
    }

    void SamplerPlugin::startLoading()
    {
        releaseRetired();
        const auto file = getInstrumentFile();
        if (file.getFullPathName() == loadedPath && (instrument != nullptr || loading)) return;
        loadedPath = file.getFullPathName();
        stopLoading = true;
        if (loader.joinable()) loader.join();
        stopLoading = false;
        if (file == juce::File()) { const juce::ScopedLock sl (instrumentLock); if (instrument != nullptr) retired.push_back (instrument); instrument.reset(); return; }
        loading = true; progress = 0.0f;
        loader = std::thread ([this, file]
        {
            auto inst = sfz::parse (file);
            progress = 0.1f;
            if (inst->error.isEmpty() || ! inst->regions.empty()) sfz::loadSamples (*inst, [this] { return stopLoading.load(); });
            if (stopLoading) { loading = false; return; }
            {
                // L'ancien instrument n'est jamais détruit ici ni par le thread audio : il attend dans « retired »
                // que plus aucune voix ne l'utilise (libéré ensuite depuis le thread des messages).
                const juce::ScopedLock sl (instrumentLock);
                if (instrument != nullptr) retired.push_back (instrument);
                instrument = inst;
            }
            // Niveau commun : chaque instrument amené au même niveau de référence (ses nuances restent les siennes).
            normGain = inst->loudnessDb > -90.0f ? juce::Decibels::decibelsToGain (juce::jlimit (-12.0f, 24.0f, referenceLevelDb - inst->loudnessDb)) : 1.0f;
            currentSwitch = inst->swDefault;
            progress = 1.0f;
            loading = false;
        });
    }

    bool SamplerPlugin::waitUntilLoaded (int timeoutMs)
    {
        const auto end = juce::Time::getMillisecondCounter() + (juce::uint32) timeoutMs;
        while (loading && juce::Time::getMillisecondCounter() < end) juce::Thread::sleep (10);
        return ! loading;
    }

    void SamplerPlugin::startPendingLoad()
    {
        if (juce::MessageManager::existsAndIsCurrentThread()) handleUpdateNowIfNeeded();
    }

    void waitForSamplers (te::Edit& edit, int timeoutMs)
    {
        for (auto* p : te::getAllPlugins (edit, false))
            if (auto* s = dynamic_cast<SamplerPlugin*> (p)) { s->startPendingLoad(); s->waitUntilLoaded (timeoutMs); }
    }

    void SamplerPlugin::initialise (const te::PluginInitialisationInfo& info) { rate = info.sampleRate; reset(); }

    void SamplerPlugin::reset()
    {
        for (auto& v : voices) v->active = false;
        sustainDown = false; pitchBend = 0; lpState[0] = lpState[1] = 0;
        noteHeld.fill (false);
    }

    void SamplerPlugin::auditionNote (int note, float velocity)
    {
        const auto w = auditionFifo.write (1);
        if (w.blockSize1 > 0) auditionQueue[(size_t) w.startIndex1] = { note, velocity };
    }

    void SamplerPlugin::chokeVoice (Voice& v)
    {
        // Voix coupée (groupe exclusif, polyphonie) : selon la zone, vite, avec son relâchement ou en off_time.
        if (! v.active || v.region == nullptr) return;
        const auto& r = *v.region;
        const float t = r.offMode == 1 ? juce::jmax (0.01f, r.release) : r.offMode == 2 ? r.offTime : 0.006f;
        v.releasing = true; v.held = false; v.stage = 4;
        v.releaseCoef = std::exp (-6.9f / (t * (float) rate));
    }

    void SamplerPlugin::startRegion (const sfz::Region& r, int key, int note, int velocity, float gainScale, float extraCents)
    {
        std::shared_ptr<sfz::Instrument> inst;
        { const juce::ScopedTryLock sl (instrumentLock); if (! sl.isLocked()) return; inst = instrument; }
        if (inst == nullptr) return;
        // Groupes exclusifs (charleston fermée qui coupe l'ouverte…), y compris par les zones « silence ».
        if (r.group != 0)
            for (auto& v : voices) if (v->active && ! v->releasing && v->region != nullptr && v->region->offBy == r.group && v->event != currentEvent) chokeVoice (*v);
        if (r.silence) return;
        auto it = inst->samples.find (r.sample.getFullPathName());
        if (it == inst->samples.end() || it->second->data.getNumSamples() == 0) return;
        // Fondus enchaînés : par contrôleur (mélange de micros, guitare acoustique / électrique) et par vélocité.
        float fade = 1.0f;
        for (auto& f : r.ccFades)
        {
            const float x = ccValues[(size_t) f.cc];
            float t = f.hi > f.lo ? juce::jlimit (0.0f, 1.0f, (x - f.lo) / (f.hi - f.lo)) : (x >= f.hi ? 1.0f : 0.0f);
            if (! f.in) t = 1.0f - t;
            fade *= std::sqrt (t);                         // courbe « puissance » : volume constant au milieu
        }
        if (r.xfVel[0] >= 0 || r.xfVel[1] >= 0)
        {
            const float lo = juce::jmax (0.0f, r.xfVel[0]), hi = juce::jmax (0.0f, r.xfVel[1]);
            fade *= std::sqrt (hi > lo ? juce::jlimit (0.0f, 1.0f, (velocity - lo) / (hi - lo)) : (velocity >= hi ? 1.0f : 0.0f));
        }
        if (r.xfVel[2] >= 0 || r.xfVel[3] >= 0)
        {
            const float lo = r.xfVel[2] >= 0 ? r.xfVel[2] : 127.0f, hi = r.xfVel[3] >= 0 ? r.xfVel[3] : 127.0f;
            fade *= std::sqrt (1.0f - (hi > lo ? juce::jlimit (0.0f, 1.0f, (velocity - lo) / (hi - lo)) : (velocity >= hi ? 1.0f : 0.0f)));
        }
        if (fade < 0.001f) return;
        // Polyphonie de la note (piano : la corde refrappée remplace la précédente) et du groupe.
        auto limit = [this, &r] (int max, auto&& same)
        {
            if (max <= 0) return;
            for (;;)
            {
                int count = 0; Voice* oldest = nullptr;
                for (auto& x : voices)
                    if (x->active && ! x->releasing && x->region != nullptr && same (*x))
                    { ++count; if (oldest == nullptr || x->age < oldest->age) oldest = x.get(); }
                if (count < max || oldest == nullptr) return;
                chokeVoice (*oldest);
            }
        };
        limit (r.notePolyphony, [&] (const Voice& x) { return x.note == note && x.region->group == r.group; });
        limit (r.polyphony, [&] (const Voice& x) { return x.region->group == r.group; });
        Voice* v = nullptr;
        for (auto& x : voices) if (! x->active) { v = x.get(); break; }
        if (v == nullptr) { v = voices[0].get(); for (auto& x : voices) if ((x->releasing && ! v->releasing) || (x->releasing == v->releasing && x->age < v->age)) v = x.get(); }
        const float vel = velocity / 127.0f, velsens = value ("velsens");
        const float vt = r.ampVeltrack / 100.0f * velsens;
        float velGain = (1.0f - vt) + vt * vel * vel;
        if (! r.velCurve.empty())
        {
            // Courbe donnée par points (amp_velcurve_N), interpolée ; 0 -> 0 et 127 -> 1 si absents.
            std::vector<std::pair<int, float>> pts = r.velCurve;
            if (pts.front().first > 0) pts.insert (pts.begin(), { 0, 0.0f });
            if (pts.back().first < 127) pts.push_back ({ 127, 1.0f });
            for (size_t k = 1; k < pts.size(); ++k)
                if (velocity <= pts[k].first) { const float f = (float) (velocity - pts[k - 1].first) / (float) juce::jmax (1, pts[k].first - pts[k - 1].first); velGain = juce::jmap (f, pts[k - 1].second, pts[k].second); break; }
            velGain = (1.0f - velsens) + velsens * velGain;
        }
        float db = r.volume;
        if (r.ampRandom > 0) db += (random.nextFloat() - 0.5f) * r.ampRandom;          // jeu humain : jamais deux coups identiques
        if (r.rtDecay > 0 && r.releaseTrigger)
            db -= r.rtDecay * (float) ((double) (clock - noteOnClock[(size_t) note]) / rate);   // le son de relâchement s'éteint avec la note
        const float gain = juce::Decibels::decibelsToGain (db) * velGain * gainScale * fade;
        const float pan = juce::jlimit (-1.0f, 1.0f, r.pan / 100.0f);
        v->owner = inst;                                  // l'éventuel ancien propriétaire reste gardé par « retired »
        v->region = &r; v->sample = it->second; v->note = note;
        v->active = true; v->held = true; v->releasing = false; v->age = ++voiceCounter;
        v->event = currentEvent;
        v->delayLeft = (int) (r.delay * rate);
        const juce::int64 start = r.offset + (r.offsetRandom > 0 ? random.nextInt (r.offsetRandom + 1) : 0);
        v->pos = (double) juce::jlimit<juce::int64> (0, (juce::int64) v->sample->data.getNumSamples() - 1, start);
        const double semis = (key - r.keycenter) * (r.pitchKeytrack / 100.0) + r.transpose + (r.tune + extraCents + value ("tune")) / 100.0;
        v->inc = std::pow (2.0, semis / 12.0) * v->sample->rate / rate;
        v->gainL = gain * std::sqrt (0.5f * (1.0f - pan)) * 1.414f;
        v->gainR = gain * std::sqrt (0.5f * (1.0f + pan)) * 1.414f;
        const float atk = juce::jmax (r.attack, value ("attack"));
        v->env = 0; v->stage = 0;
        v->attackInc = 1.0f / (float) juce::jmax (1.0, atk * rate);
        v->holdLeft = r.hold * (float) rate;
        v->sustain = juce::jlimit (0.0f, 1.0f, r.sustain / 100.0f);
        v->decayCoef = r.decay > 0 ? std::exp (-6.9f / (r.decay * (float) rate)) : 0.0f;
        v->releaseCoef = std::exp (-6.9f / (juce::jmax (0.005f, r.release * value ("release")) * (float) rate));
    }

    void SamplerPlugin::noteOn (int note, int velocity)
    {
        std::shared_ptr<sfz::Instrument> inst;
        { const juce::ScopedTryLock sl (instrumentLock); if (! sl.isLocked()) return; inst = instrument; }
        if (inst == nullptr) return;
        // Touches de commutation : changent l'articulation, ne jouent pas.
        bool isSwitch = (inst->swLo >= 0 && note >= inst->swLo && note <= inst->swHi) || inst->keyswitchNames[(size_t) note].isNotEmpty();
        if (! isSwitch) for (auto& r : inst->regions) if (r.swLast == note) { isSwitch = true; break; }
        if (isSwitch) { currentSwitch = note; return; }
        if (inst.get() != ccSource) { ccValues = inst->ccDefaults; ccSource = inst.get(); }   // contrôleurs de départ de l'instrument
        // Touche rangée ailleurs (batterie au format General MIDI) : joue la zone de la touche cible, accordée.
        const int key = inst->remap[(size_t) note] >= 0 ? inst->remap[(size_t) note] : note;
        const float cents = inst->remapTune[(size_t) note];
        int othersHeld = 0;
        for (int k = 0; k < 128; ++k) if (k != note && noteHeld[(size_t) k]) ++othersHeld;
        noteVelocity[(size_t) note] = velocity;
        noteHeld[(size_t) note] = true;
        noteOnClock[(size_t) note] = clock;
        const int counter = ++seqCounter[(size_t) key];
        ++currentEvent;                                    // zones d'une même touche : jamais coupées entre elles
        const float rnd = random.nextFloat();
        const int sw = currentSwitch.load();
        for (auto& r : inst->regions)
        {
            if (r.releaseTrigger || key < r.lokey || key > r.hikey || velocity < r.lovel || velocity > r.hivel) continue;
            if (r.swLast >= 0 && r.swLast != sw) continue;
            if ((r.trigger == 2 && othersHeld > 0) || (r.trigger == 3 && othersHeld == 0)) continue;   // première note / note liée
            bool ccOk = true;
            for (auto& [cc, lo, hi] : r.ccRanges) if (ccValues[(size_t) cc] < lo || ccValues[(size_t) cc] > hi) { ccOk = false; break; }
            if (! ccOk) continue;
            if (r.seqLength > 1 && ((counter - 1) % r.seqLength) + 1 != r.seqPosition) continue;
            if (rnd < r.lorand || rnd >= r.hirand) continue;
            startRegion (r, key, note, velocity, 1.0f, cents);
        }
    }

    void SamplerPlugin::noteOff (int note)
    {
        noteHeld[(size_t) note] = false;
        for (auto& v : voices)
            if (v->active && v->held && v->note == note)
            {
                v->held = false;
                if (! sustainDown && ! v->region->oneShot) { v->releasing = true; v->stage = 4; }
            }
        // Échantillons de relâchement (bruit des étouffoirs, fin de coup d'archet…).
        std::shared_ptr<sfz::Instrument> inst;
        { const juce::ScopedTryLock sl (instrumentLock); if (! sl.isLocked()) return; inst = instrument; }
        if (inst == nullptr) return;
        const int key = inst->remap[(size_t) note] >= 0 ? inst->remap[(size_t) note] : note;
        const int velocity = juce::jmax (1, noteVelocity[(size_t) note]);
        const int sw = currentSwitch.load();
        ++currentEvent;
        for (auto& r : inst->regions)
        {
            if (! r.releaseTrigger || key < r.lokey || key > r.hikey || velocity < r.lovel || velocity > r.hivel || (r.swLast >= 0 && r.swLast != sw)) continue;
            bool ccOk = true;
            for (auto& [cc, lo, hi] : r.ccRanges) if (ccValues[(size_t) cc] < lo || ccValues[(size_t) cc] > hi) { ccOk = false; break; }
            if (ccOk) startRegion (r, key, note, velocity, 1.0f, inst->remapTune[(size_t) note]);
        }
    }

    void SamplerPlugin::renderVoices (float* L, float* R, int start, int n)
    {
        for (auto& vp : voices)
        {
            auto& v = *vp;
            if (! v.active) { if (v.owner != nullptr) v.owner.reset(); continue; }   // jamais le dernier lien : rien n'est libéré ici
            int skip = 0;
            if (v.delayLeft > 0) { skip = juce::jmin (n, v.delayLeft); v.delayLeft -= skip; if (skip >= n) continue; }
            const auto& data = v.sample->data;
            const int len = data.getNumSamples();
            const float* d0 = data.getReadPointer (0);
            const float* d1 = data.getNumChannels() > 1 ? data.getReadPointer (1) : d0;
            const auto& r = *v.region;
            const juce::int64 endPos = r.end > 0 ? juce::jmin<juce::int64> (r.end, len - 1) : len - 1;
            const bool looping = r.loop && r.loopEnd > r.loopStart && r.loopEnd < len;
            const double bend = std::pow (2.0, pitchBend * 2.0 / 12.0);
            for (int i = skip; i < n; ++i)
            {
                // Enveloppe.
                switch (v.stage)
                {
                    case 0: v.env += v.attackInc; if (v.env >= 1.0f) { v.env = 1.0f; v.stage = v.holdLeft > 0 ? 1 : 2; } break;
                    case 1: if (--v.holdLeft <= 0) v.stage = 2; break;
                    case 2: if (v.decayCoef > 0) { v.env = v.sustain + (v.env - v.sustain) * v.decayCoef; if (std::abs (v.env - v.sustain) < 1.0e-4f) v.stage = 3; } else { v.env = v.sustain > 0 ? v.sustain : v.env; v.stage = 3; } break;
                    case 3: break;
                    default: v.env *= v.releaseCoef; if (v.env < 1.0e-4f) { v.active = false; } break;
                }
                if (! v.active) break;
                // Lecture interpolée (Hermite).
                const int p = (int) v.pos;
                const float t = (float) (v.pos - p);
                auto at = [&] (const float* d, int k) { return d[juce::jlimit (0, len - 1, k)]; };
                auto herm = [&] (const float* d)
                {
                    const float y0 = at (d, p - 1), y1 = at (d, p), y2 = at (d, p + 1), y3 = at (d, p + 2);
                    const float c1 = 0.5f * (y2 - y0), c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3, c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
                    return ((c3 * t + c2) * t + c1) * t + y1;
                };
                const float sl = herm (d0), sr = herm (d1);
                L[start + i] += sl * v.gainL * v.env;
                R[start + i] += sr * v.gainR * v.env;
                v.pos += v.inc * bend;
                if (looping && v.pos >= (double) r.loopEnd && ! (v.releasing && r.loop && false)) v.pos -= (double) (r.loopEnd - r.loopStart);
                if (v.pos >= (double) endPos) { v.active = false; break; }
            }
        }
    }

    void SamplerPlugin::applyToBuffer (const te::PluginRenderContext& fc)
    {
        if (fc.destBuffer == nullptr) return;
        auto& buf = *fc.destBuffer;
        const int n = fc.bufferNumSamples, start = fc.bufferStartSample;
        buf.clear (start, n);
        if (buf.getNumChannels() == 0) return;
        float* L = buf.getWritePointer (0);
        float* R = buf.getNumChannels() > 1 ? buf.getWritePointer (1) : buf.getWritePointer (0);
        int pos = 0;
        auto renderTo = [&] (int end) { if (end > pos) { renderVoices (L, R, start + pos, end - pos); pos = end; } };
        if (fc.bufferForMidiMessages != nullptr)
        {
            fc.bufferForMidiMessages->sortByTimestamp();
            for (auto& msg : *fc.bufferForMidiMessages)
            {
                renderTo (juce::jlimit (0, n, juce::roundToInt (msg.getTimeStamp() * rate)));
                if (msg.isNoteOn()) noteOn (msg.getNoteNumber(), msg.getVelocity());
                else if (msg.isNoteOff()) noteOff (msg.getNoteNumber());
                else if (msg.isSustainPedalOn()) sustainDown = true;
                else if (msg.isSustainPedalOff())
                {
                    sustainDown = false;
                    for (auto& v : voices) if (v->active && ! v->held && ! v->releasing && ! v->region->oneShot) { v->releasing = true; v->stage = 4; }
                }
                else if (msg.isPitchWheel()) pitchBend = (msg.getPitchWheelValue() - 8192) / 8192.0f;
                else if (msg.isController()) ccValues[(size_t) msg.getControllerNumber()] = (float) msg.getControllerValue();
                else if (msg.isAllNotesOff() || msg.isAllSoundOff()) for (auto& v : voices) v->active = false;
            }
        }
        {
            const auto rd = auditionFifo.read (auditionFifo.getNumReady());
            for (int k = 0; k < rd.blockSize1 + rd.blockSize2; ++k)
            {
                const auto& [note, vel] = auditionQueue[(size_t) (k < rd.blockSize1 ? rd.startIndex1 + k : rd.startIndex2 + k - rd.blockSize1)];
                if (vel > 0.0f) noteOn (note, juce::jlimit (1, 127, juce::roundToInt (vel * 127.0f))); else noteOff (note);
            }
        }
        renderTo (n);
        clock += n;
        // Sortie : brillance (passe-bas doux), largeur stéréo, volume.
        const float gain = juce::Decibels::decibelsToGain (value ("volume")) * normGain.load(), width = value ("width");
        const float tone = value ("tone");
        const float cutoff = 800.0f * std::pow (25.0f, tone);
        const float a = tone >= 0.999f ? 1.0f : 1.0f - std::exp (-juce::MathConstants<float>::twoPi * cutoff / (float) rate);
        for (int i = start; i < start + n; ++i)
        {
            float l = L[i], r = R[i];
            if (a < 1.0f) { lpState[0] += a * (l - lpState[0]); lpState[1] += a * (r - lpState[1]); l = lpState[0]; r = lpState[1]; }
            const float mid = 0.5f * (l + r), side = 0.5f * (l - r) * width;
            L[i] = (mid + side) * gain;
            if (R != L) R[i] = (mid - side) * gain;
        }
    }
}
