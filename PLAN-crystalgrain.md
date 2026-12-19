# Plan: Kristallbasiertes Filmkorn-Modul für darktable ("crystalgrain")

Stand: 19.12.2026, Basis darktable master (nach 5.6, Richtung 5.8).
Ziel: ein Modul nach dem Vorbild von AaronFilm (physikbasierte Silberhalogenid-Simulation statt Filter), eingebaut in darktable.

## Status (Fork jonathanschmitz/darktable, Branch `crystalgrain`)

| Meilenstein | Status |
|---|---|
| M1 Modulgerüst (`src/iop/crystalgrain.c`, Registrierung CMake + iop_order) | ✅ in `9a464c93`ff (Fork-Branch) |
| M2 Worley-Kristallfeld (CPU) | ✅ implementiert |
| M3 Entwicklung + Poisson + Kanal-Trennung | ✅ implementiert |
| M4 Dye-Cloud-Blur, Tiling + overlap, Fast-Pipe | ✅ implementiert |
| M0 Build (cmake, deps, kompilieren) | ⏳ offen — vom Nutzer später |
| M5 OpenCL-Pfad | ⏳ offen |
| M6 Halation-Modul | ⏳ offen |
| M7 Presets, Doku, Tests, PR | Presets ✅, Doku/Tests offen |

Hinweis: vl-Parameter weichen leicht vom Entwurf ab (bewusst): `size_spread`/`sens_spread`
haben zusätzlich `structure` (Mischung Worley ↔ Pixelrauschen) erhalten; `seed` ist ein
Float-Slider (0 = Dateiname-Hash).

---

## 0. Ausgangslage im darktable-Code (geprüft am Master)

| Datei | Stand | Relevanz |
|---|---|---|
| `src/iop/grain.c` | klassisch: arbeitet in Lab (display-referred), Simplex-Noise in 3 Oktaven (Spektrum an echte Film-Scans gefittet), Papier-Response-LUT (`midtones_bias`), Kanal wählbar (Hue/Sat/L/RGB), hash aus Dateiname | Vorlage für Modulgerüst, LUT-Muster, OpenCL-Koordinaten-Trick |
| `src/iop/bloom.c` | Threshold → Box-Blur (h/v) → Screen-Blend, OpenCL mit lokalen Buffern, `tiling_callback` | Vorlage für Halation-Teil und Blur-Kernel |
| `src/iop/spektrafilm.c` | existiert auf Master: physikalische Filmsimulation (spektrale Emulsions- und Papierdaten, Film-Exposure in EV, Entwicklung mit Schichtinterferenz, Print auf Papier). Korn dort als Emulsions-Parameter (granularity, grain strength, uniformity, sublayer particle scale, density floor, grain blur, dye cloud size, recovery) | das ist bereits "AaronFilm ohne Körnchen-Struktur" |
| `src/iop/` | kein eigenes `halation`-Modul; Issue darktable#21235 (Vorschlag, nicht gemergt) | Halation separat planen |

**Strategische Empfehlung:** nicht bei null anfangen und nicht spektrafilm duplizieren. Bauen:

1. **`src/iop/crystalgrain.c`** (neu): nur das Korn physikalisch — echtes, prozedural erzeugtes Kristallfeld (Worley/Cellular-Noise) + Poisson-Entwicklung. Das ist genau die Lücke, die weder grain.c (statistisches Rauschen) noch spektrafilm (Emulsions-Parameter ohne Körnchenstruktur) füllen. Nebenprodukt: der darktable-Zoom wird zum "Grain Microscope".
2. **Halation** als separates kleines Modul (basiert auf bloom.c), optional PR für Issue #21235.

Nicht-Ziele: keine spektrale Emulsionssimulation (spektrafilm), kein Entwicklungstiming, keine Scan-Physik.

---

## 1. Ziel und Umfang

Neues IOP mit diesen Merkmalen:

1. kristallbasiertes Kornfeld, deterministisch und seedbar (Reproduzierbarkeit, Video-Stabilität)
2. Poisson-Entwicklung: Kornamplitude folgt automatisch `σ ∝ sqrt(p(1−p)/n)` — maximal in Mitteltönen, auslaufend in Schatten/Lichtern (das macht grain.c nur über eine handgestrickte LUT)
3. kanalgetrennt (RGB-Schichten), Farbkorn in Schatten
4. Dye-Cloud: räumlich korreliertes Korn (bandbegrenzt, kein weißes Rauschen)
5. Presets: "Liminal 640T" (Tungsten, starke Halation, feines Korn), "Tri-X 400" (grob), "Portra 400" (fein, warm)

Parameterüberblick (`dt_iop_crystalgrain_params_t`, Version 1):

| Parameter | Min/Max | Default | Bedeutung |
|---|---|---|---|
| `crystals_per_px` | 1–10000 (log) | 300 | Körnigkeit: entspricht "14,7 Mrd." bei 48 MP (= ~306/Px) |
| `grain_size` | 0.1–20 px | 1.0 | Kristallgröße in Weltbild-Pixeln |
| `size_spread` | 0–1 | 0.5 | Streuung der Kristallgrößen (Log-Normal) |
| `sens_spread` | 0–1 | 0.3 | Streuung der Kristallempfindlichkeiten |
| `film_exposure_ev` | −4…+4 | 0 | verschiebt p-Kurve (wie spektrafilm "film exposure") |
| `contrast` (γ) | 0.5–2.5 | 1.2 | Steilheit der D–logE-Kurve |
| `strength` | 0–100 % | 50 | Gesamtamplitude des Korns |
| `color_grain` | 0–100 % | 30 | Kanal-Unähnlichkeit (Farbkorn) |
| `uniformity` | 0–100 % | 100 | Konzentration auf Mitteltöne (= midtones_bias-Ersatz) |
| `density_floor` | 0–0.5 | 0.02 | Schleier: Korn verschwindet nicht ganz in Tiefen |
| `sublayers` | 1–3 | 2 | zusätzliche feinere Kristallebenen |
| `seed` | int | Hash(Dateiname) | Determinismus |
| `debug_show_crystals` | bool | false | zeigt das Kristallfeld als Luminanz (Grain-Microscope-Debug) |

Halation (eigenes Modul `halation.c`): `radius`, `threshold`, `strength`, `hue`, `saturation`.

---

## 2. Architektur: Position in der Pixelpipe

Reihenfolge im Standard-Pipe:

```
RAW → demosaic → colorin → (whitebalance) → color calibration → exposure
    → [crystalgrain] → filmic / agx (Tonemapping, Inversion)
    → colorout → Lab-Module (u. a. grain, bloom) → sharpen → output
```

Begründung:

1. Korn entsteht in der **Negativdichte**, also vor Tonemapping und vor der Inversion. Das Modul gibt ein **relatives Dichtedelta** aus (multiplikativ im linearen Raum, siehe 4.2), damit filmic die Kurve korrekt weiterverarbeitet.
2. `default_colorspace()` → `IOP_CS_RGB` (linear scene-referred). Der Pipe ist an dieser Stelle garantiert in RGB; darktable fügt bei Bedarf automatisch Konvertierungen ein.
3. `default_group()` → `IOP_GROUP_EFFECT | IOP_GROUP_EFFECTS` (kreativ, wie grain/bloom).
4. `flags()` → `IOP_FLAGS_INCLUDE_IN_STYLES | IOP_FLAGS_SUPPORTS_BLENDING`.
5. Das Modul verlangt vollen Farbpuffer: `dt_iop_have_required_input_format(4, ...)`.

---

## 3. Algorithmen

### 3.1 Kristallfeld (Worley/Cellular-Noise, prozedural)

Kein Speicher für "Milliarden Kristalle": Jeder Pixel leitet seine Kristallzugehörigkeit per Hash ab.

- Zellgröße `S` in **Weltbild-Pixeln** (nicht ROI-/Zoom-Pixeln): Position `wx = (roi_out->x + i) / roi_out->scale`, `wy = (roi_out->y + j) / roi_out->scale` — exakt das Koordinatenschema aus grain.c, aber ohne dessen Skalierungsbruchstücke.
- Zelle `(cx, cy) = floor((wx, wy) / S)`. Pro Zelle per Hash:
  - Zentrum `c = (cx + h1, cy + h2) · S` (h in [0,1)²),
  - Größe `g` aus Log-Normal-Verteilung (über `size_spread`),
  - Empfindlichkeit `s` aus [0,1] (`sens_spread`).
- Der Pixel gehört zum **nächstgelegenen Zentrum** unter den 3×3 Nachbarzellen (Standard-Worley). Nur 9 Distanzberechnungen pro Pixel.
- **Sublayer:** 2–3 Ebenen mit `S`, `S/4`, `S/16`; Deckung gewichtet (entspricht "sublayer particle scale" aus spektrafilm: grobe Kristalle über feineren).
- Hash-Funktion: einfacher Integer-Hash über `(cx, cy, sublayer, seed)`. **Niemals modulo der ROI-Breite** (grain.c kommentiert explizit, dass sein `hash % width` Tiling unmöglich macht — das wollen wir bewusst vermeiden, unser Feld ist tile-sicher).
- Ergebnis: deterministisch, bei Zoom > 100 % sichtbare Zellenstruktur → "Grain Microscope" ist der normale darktable-Zoom plus optionalem `debug_show_crystals`.

Kosten: ~2 Ebenen × 9 Zellen × (Hash + Distanz) ≈ 40–80 Flops/Px. OpenCL-tauglich.

### 3.2 Entwicklung (Poisson) und Dichte

Pro Kanal `i` (R, G, B):

1. Belichtung: `E_i = in_i · 2^film_exposure_ev`.
2. Entwicklungs-Wahrscheinlichkeit über eine logistische D–logE-Kurve (je Kanal anderer Schwellwert und γ):
   `p_i = 1 / (1 + exp(−γ_i · (log2(E_i) − log2(E_mid_i))))`.
3. Entwickelter Anteil in einer Fläche mit `n` Kristallen pro Pixel ist `Binomial(n, p_i)`: Mittelwert `p_i`, Varianz `p_i(1−p_i)/n`. Daraus die Kornamplitude:
   `σ_D,i = strength · sqrt(p_i(1−p_i) / n_i) · size_factor` mit `n_i = crystals_per_px · g_i²` (g = mittlere Kristallfläche), `size_factor ≈ g / S`.
   - Automatisch: σ → 0 in Schatten und Lichtern (p→0 bzw. p→1), Maximum bei p = 0,5. Genau das, was grain.c über die Papier-Response-LUT nur angenähert hat.
4. Implementierung ohne echtes Sampling pro Kristall (bei n≈300 zu teuer): deterministisches, normalverteiltes Rauschfeld `δ ~ N(0, σ_D,i)` pro Kanal und Ebene. **Nur bei sehr grobem Korn** (n < ~20) optional echtes Binomial-Sampling über die Kristallliste der Zelle (bleibt lokal, da Worley-Zellen klein).
5. Ausgabe multiplikativ (Dichtedelta → Transmissionsdelta), linear bleiben:
   `out_i = in_i · 10^(−δ_i)` (Negativ; bei Positiv-Filmen statt − das Vorzeichen über einen Parameter).
6. `density_floor`: `σ_D += floor` aufpumpen, damit Korn in Tiefen nicht verschwindet.
7. `color_grain`: unabhängiges Rauschfeld pro Kanal (Farbkorn); bei 0 alle Kanäle dasselbe Feld (Luminanzkorn, wie grain.c im L-Modus).

### 3.3 Dye-Cloud (räumliche Korrelation)

- Jeder entwickelte Kristall hinterlässt einen Fleck der Größe `g`: das Korn ist bandbegrenzt (Peak bei Frequenz ~ 1/g), kein weißes Rauschen.
- Umsetzung: Rauschfelder einmal mit separablem Blur glätten, `σ_blur ≈ g/2`. Primitiv: 2–3 Box-Iterationen via `dt_box_mean`/`common/box_filters.h` oder Blur-Kernel aus bloom.c.
- Alternative (billig, erprobt): Spektrum über 2–3 Simplex-Oktaven mit gefitteten Amplituden wie `_octave_f[]`/`a[]` in grain.c. Empfohlene Kombination: Worley-Feld liefert die **Struktur** (Zoom), die Oktaven-Mischung das **Spektrum** (perzeptiv). Beides multiplikativ verknüpft.

### 3.4 Halation (separates Modul, Vorbild bloom.c)

Physik: Licht streut in der Emulsion, wird an der Basis totalreflektiert und belichtet v. a. die rotsensitive Schicht erneut → großer, warmer Halo.

1. `L = luma(in)` im linearen Raum.
2. `H = max(L − threshold, 0)`.
3. Mehrfach blurren: Radien `r`, `2r`, `4r` (Box-Blur wie bloom, `BOX_ITERATIONS`) und gewichtet addieren — bildet den langen "Tail" der Punktstreufunktion (Totareflexion) nach; ein einzelner Gauß reicht nicht.
4. Halo auf den **Rotkanal** additiv zurücklegen, warm getönt (`hue` um ~25°, Film-Orange), `saturation` skaliert die Farbigkeit.
5. Nur in linearem Licht (IOP_CS_RGB, vor filmic) — das ist der Kern des Kommentars in Issue #21235 (Donatzsky): Bloom kann das nicht, weil er in Lab auf L arbeitet.

Position im Pipe: direkt nach crystallgrain, vor filmic. Übernahme von bloom.c: Threshold-Kernel, h/v-Blur mit `dt_opencl_local_buffer_t`, Mix-Kernel — nur statt Screen-Blend auf L ein additiver, getönter Zugriff auf Kanal R.

---

## 4. Implementierung in darktable (Checkliste)

Dateien:

1. `src/iop/crystalgrain.c` — Modulgerüst nach grain.c/bloom.c:
   - `DT_MODULE_INTROSPECTION(1, dt_iop_crystalgrain_params_t)`
   - `name()`, `description()`, `flags()`, `default_group()`, `default_colorspace() → IOP_CS_RGB`
   - `init()`, `init_pipe()`, `cleanup_pipe()`, `commit_params()`, `legacy_params()` (Version 1 initial anlegen, damit spätere Änderungen migrierbar sind)
   - `process()` CPU mit `DT_OMP_FOR()`
   - `process_cl()` GPU unter `#ifdef HAVE_OPENCL`
   - `tiling_callback()` (Details unten)
   - `gui_init()` mit `dt_bauhaus_slider_from_params` je Parameter (+`dt_bauhaus_slider_set_format`, Tooltips)
   - Presets in `gui_init()` via `dt_iop_presets_add(...)` ("Liminal 640T", "Tri-X 400", "Portra 400")
   - Ende der Datei: Modelines (tools/update_modelines.py), clang-format-konform
2. `src/iop/kernels/crystalgrain.cl` — Kernel `crystalgrain` (Worley + p + δ) und ggf. Blur-Kernel. Eintrag in `data/kernels/programs.conf` (neue Programmnummer; Muster: grain = 48, bloom = 12). In `init_global()`: `dt_opencl_create_kernel(program, "crystalgrain")`.
3. `src/iop/halation.c` + `src/iop/kernels/halation.cl` + programs.conf-Eintrag — Kopie des bloom-Musters mit den Änderungen aus 3.4.
4. `src/iop/CMakeLists.txt` — prüfen, ob Module per `file(GLOB ...)` aufgenommen werden (dann nichts zu tun), sonst eintragen.
5. Doku: Eintrag im dtdocs-Repo (`usermanual/module-reference/processing-modules/...`, Vorbild: Grain-Seite mit "Technical information"-Block).
6. Build: `./build.sh` mit Release, Test mit `darktable --conf opencl=...` und `darktable-cli`.

### 4.1 process() CPU (Pseudocode)

```c
void process(dt_iop_module_t *self, dt_dev_pixelpipe_iop_t *piece,
             const void *const ivoid, void *const ovoid,
             const dt_iop_roi_t *const roi_in, const dt_iop_roi_t *const roi_out)
{
  if(!dt_iop_have_required_input_format(4, self, piece->colors, ivoid, ovoid, roi_in, roi_out))
    return;
  const dt_iop_crystalgrain_data_t *d = piece->data;
  // Zwischenpuffer für Kornfelder, s. 4.2
  DT_OMP_FOR()
  for(int j = 0; j < roi_out->height; j++)
  {
    float *in  = ((float *)ivoid) + (size_t)4 * roi_out->width * j;
    float *out = ((float *)ovoid) + (size_t)4 * roi_out->width * j;
    for(int i = 0; i < roi_out->width; i++)
    {
      const float wx = (roi_out->x + i) / roi_out->scale;   // Weltkoordinaten
      const float wy = (roi_out->y + j) / roi_out->scale;
      float g = 0.f;
      for(int s = 0; s < sublayers; s++)
        g += worley_grain_delta(wx, wy, s, d, in);          // 3.1 + 3.2
      out[0] = in[0] * powf(10.f, -d->strength_scale * g * /* Gewicht Rot */ 1.f);
      out[1] = in[1] * powf(10.f, -d->strength_scale * g * w_g);
      out[2] = in[2] * powf(10.f, -d->strength_scale * g * w_b);
      out[3] = in[3];
      in += 4; out += 4;
    }
  }
}
```

### 4.2 process_cl() GPU

Muster bloom.c:

- Kernel-Args: `dev_in`, `dev_out`, `width`, `height`, `seed`, alle skalierten Params; Konstanten per `dt_opencl_copy_host_to_device_constant`.
- Enqueue: `dt_opencl_enqueue_kernel_2d_args(devid, kernel, width, height, CLARG(...))`.
- Korn-Delta in einen temporären Buffer (Bucket-Chain à la `NUM_BUCKETS`), Blur h/v mit `dt_opencl_local_buffer_t` + `dt_opencl_local_buffer_opt`, dann Mix in `dev_out`.
- Größen-Makros `ROUNDUPWD`/`ROUNDUPDHT`, lokaler Speicher via `CLLOCAL`.
- Fehlerpfad: alle `cl_mem` im `error:`-Label freigeben, Fehler-Code zurück.

### 4.3 Tiling (wichtig!)

`tiling_callback()` nach Bloom-Muster:

```c
void tiling_callback(dt_iop_module_t *self, dt_dev_pixelpipe_iop_t *piece,
                     const dt_iop_roi_t *roi_in, const dt_iop_roi_t *roi_out,
                     dt_develop_tiling_t *tiling)
{
  tiling->factor = 3.0f;                    // in + out + Kornfeld
  tiling->factor_cl = 2.0f + NUM_BUCKETS * 0.25f;
  tiling->maxbuf = 1.0f;
  tiling->overhead = 0;
  tiling->overlap = 2 * (int)ceilf(max_grain_blur_radius / roi_out->scale); // Dye-Cloud/Blur
  tiling->align = 1;
}
```

Regeln:

1. **Alle Rauschkoordinaten absolut** (Weltkoordinaten), nie relativ zur Kachel: Kacheln rechnen identisch, keine Naht.
2. `overlap` = Radius des Korn-Blurs (Dye-Cloud) und ggf. Halation-Radius, in ROI-Skala umgerechnet.
3. grain.c setzt absichtlich kein Tiling (Hash mod width bricht es) — wir machen es umgekehrt und gewinnen Vorschau-Performance.
4. Bei `scale < 1` (Vorschau) wird die Zellgröße in Weltpixeln beibehalten: `wx, wy` skalieren automatisch korrekt (Zoom-konsistentes Korn, kein "aufgeblasenes" Muster).

### 4.4 Randfälle

- **Fast-Pipe** (`dt_pipe_is_fast`): kristallfeld nur mit 1 Ebene und ohne Dye-Cloud-Bur rechnen, damit die Vorschau beim Schieber-Ziehen flüssig bleibt (Muster: grain.c `fastmode`).
- **32-bit/TIFF-Export**: funktioniert, da 4×float-Pipe.
- **Zoom-out (scale < 0.25)**: Korn wird ohnehin unresolvable; ggf. auf ein Sample pro Ausgabepixel reduzieren (Muster: grain.c rank-1-Lattice-Downsampling mit Fibonacci-Zahlen `fib1/fib2`).
- **Aspect-Ratio**: Korn ist isotrop; `dt_pixel_aspect_ratio` nur bei extremen Seitenverhältnissen relevant (ignorierbar, dokumentieren).
- **Video/Serien**: `seed`-Default aus Dateiname-Hash (wie grain.c), damit nicht jede Datei identisches Korn bekommt.

---

## 5. Performance-Abschätzung

- CPU: ~40–80 Flops/Px für Worley + `expf`/`logf` + Blur. Mit `DT_OMP_FOR` bei 48 MP Fullres grob 1–3 s (einmalig beim Export).
- OpenCL: ~10–50 ms Fullres 48 MP; Vorschau (skaliert, ggf. Fast-Pipe) interaktiv. Memory: 1 float-Buffer + Buckets, im Rahmen von bloom.
- Feuerprobe: AaronFilm braucht 30 s am iPhone (Neuronale/CPU) — darktable auf GPU ist hier klar im Vorteil.

---

## 6. Tests und Abnahme

1. **Statistik-Rampe (objektiv):** synthetisches Gradationskeil-Bild über `darktable-cli` entwickeln; pro Helligkeitsstufe Streuung messen. Erwartung: σ(L) ∝ sqrt(p(1−p)/n), Peak bei Mitteltönen, symmetrisch. Verifikation der Poisson-Kurve mit verschiedenen `crystals_per_px` (σ ∝ 1/sqrt(n)).
2. **Mittelwerts-Erhaltung:** Korn ist zentriert (δ symmetrisch) → Mittelwert pro Stufe ändert sich um < 0,5 %.
3. **Determinismus:** gleicher Seed → bit-identisch (CPU; GPU ≤ 1 LSB). Seed-Wechsel → anderes Korn.
4. **Tiling-Nahtfreiheit:** Export mit Tiling an/aus vergleichen → Pixel-Diff an Kachelgrenzen = 0. Vorschau vs. Fullres konsistent (Weltkoordinaten).
5. **Zoom-Konsistenz:** Korn bei 50/100/200 % Zoom gleich "klein" relativ zum Bild (Skalierungsregel 4.3.4).
6. **Spektrum:** 2D-FFT des Kornfelds gegen gescannten Tri-X-400/Portra-400-Vergleich — 1/f-Anteil bei niedrigen Frequenzen, Peak bei ~1/g (grain.c-Oktaven als Startpunkt).
7. **Integration:** `test/`-Suite (darktable-cli), `clang-format`, keine neuen Compiler-Warnungen, `tools/update_modelines.py` ausführen.
8. **Manuell:** Presets, Halation-Nachtbild (Tokio/Cyberpunk-Stil), Grain Microscope bei 400 % Zoom.

---

## 7. Meilensteine (geschätzte Aufwände)

| Meilenstein | Inhalt | Aufwand |
|---|---|---|
| M0 | darktable master bauen, grain.c/bloom.c/spektrafilm.c lesen | 0,5 Tag |
| M1 | Modulgerüst: Dateien, Registry, GUI, Dummy-process → Modul erscheint in Effekt-Gruppe | 0,5–1 Tag |
| M2 | Worley-Feld (CPU): Debug-Ansicht, Seed/Determinismus, Zoom-Verhalten | 1 Tag |
| M3 | Entwicklung + Poisson + Kanal-Trennung; Rampe-Test grün | 1–2 Tage |
| M4 | Dye-Cloud-Blur, Tiling + overlap, Fast-Pipe | 0,5–1 Tag |
| M5 | OpenCL-Pfad (Kernel, programs.conf, Perf-Ziele) | 1–2 Tage |
| M6 | Halation-Modul (aus bloom.c abgeleitet) | 1 Tag |
| M7 | Presets, Dokumentation (dtdocs), Tests, PR-Vorbereitung | 1–2 Tage |
| **Summe** | | **ca. 6–10 Tage** |

---

## 8. Entscheidungen (mit Empfehlung)

1. **Eigenes Modul vs. spektrafilm erweitern:** eigenes `crystalgrain`-Modul. spektrafilm deckt Farb-/Papierphysik ab, sein Korn bleibt aber statistisch (Emulsionsparameter) und ist nicht hineinzoombar. Beides koexistiert sauber (crystalgrain vor filmic, spektrafilm kann zusätzlich laufen).
2. **Halation separat:** als eigenes Modul (auch ohne Korn nutzbar; PR-Kandidat für Issue #21235). Nicht in crystallgrain packen.
3. **Dichte- vs. Transmissionsraum:** Dichtedelta im linearen Raum, Ausgabe multiplikativ `10^(−δ)`. filmic macht danach die Inversion und Kurve.
4. **Arbeitsfarberraum:** IOP_CS_RGB (linear scene-referred). Lab (wie grain.c) ist für Physik ungeeignet.
5. **Grain Microscope:** kein eigenes UI; der dt-Zoom liefert es. Optional `debug_show_crystals`.

## 9. Offene Punkte

1. Soll der Korn-"charakter" pro Preset über Datenkurven (gemessene D–logE wie spektrafilm) oder über die 4 Parameter (γ, Schwellwert, spread, floor) eingestellt werden? Empfehlung: erst Parameter, Datenkurven als späteres Format (Params-Version 2 + legacy_params).
2. Positiv-/Negativ-Umschaltung (Vorzeichen δ) — Default Negativ.
3. Braucht es Interlayer-Kreuzkopplung der Entwicklung (wie spektrafilm)? Vermutlich nein für den Korn-Look; dokumentieren.

## 10. Referenzen

- `src/iop/grain.c` und `src/iop/bloom.c` (darktable master, Stand Dez 2026) — Muster
- `src/iop/spektrafilm.c` (darktable master) — physikalisches Vorbild inkl. Korn-Parameter
- darktable Issue #21235 ("halation"-Vorschlag, inkl. Diskussion zu scene-referred/Totalreflexion)
- dtdocs 5.8: Module grain und spektrafilm (Parameterbeschreibungen)
- PetaPixel, 15.12.2026: "This Film-Loving iPhone Camera App Simulates 14.7 Billion Silver Halide Crystals" (AaronFilm, aanalog.co)
- darktable API: `develop/tiling.h` (dt_develop_tiling_t), `common/opencl.h`, `iop/iop_api.h`, `data/kernels/programs.conf`
