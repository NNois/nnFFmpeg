# FFmpeg 9.1 — Broadcast Edition

## Docs par sujet
- [HAP.md](HAP.md) — Hap 1/Alpha/Q/M/A/R/HDR (usage encodeur + options)
- [BASIS_UNIVERSAL.md](BASIS_UNIVERSAL.md) — backend BC7/BC6H de Hap R/HDR
- [H265-ALPHA.md](H265-ALPHA.md) — HEVC alpha en encodage et en décodage, x265 multilib et VideoToolbox
- [BINK2.md](BINK2.md) — décodeur Bink Video 2 (SDK RAD)
- [KTX2.md](KTX2.md) — images `.ktx2` : BC7 + mip-maps (netteté du moteur AdFlocon) + zstd, encodeur et décodeur (ffplay, mpv)
- [NDI.md](NDI.md) — device NDI (libndi_newtek) entrée/sortie
- [DECKLINK.md](DECKLINK.md) — cartes Blackmagic (device decklink)
- [SUPER-RESOLUTION.md](SUPER-RESOLUTION.md) — upscale IA avec alpha : libplacebo + shaders CNN, filtre `sr_rtx` (NVIDIA RTX VSR)
- [LIBVPXENC.md](LIBVPXENC.md) — VP9 alpha : auto-sélection du pixel format (formats expérimentaux masqués), erreur ABI libvpx

## Socle commun et accélération

[`build-common.sh`](../build-common.sh) regroupe les options de configuration et les
contrôles des codecs, de SRT, des sous-titres (`ass`, `subtitles`) et d’OpenColorIO
(`ocio`). Le script Windows y ajoute les SDK, les pilotes vidéo et les chemins de
liaison locaux. Les tests vérifient le rendu de texte et l’effet d’une LUT sur les
couleurs et l’alpha.

Sous Windows, le pilote Intel et le matériel déterminent quels encodeurs
`h264_qsv`, `hevc_qsv` et `av1_qsv` fonctionnent. Sélectionner l’encodeur explicitement.
NVENC et Quick Sync coexistent. Le partage de textures D3D11 de Flocon est propre à
Windows. Les futurs portages nécessiteront un chemin natif pour les textures, par
exemple DMA-BUF et VA-API sous Linux ou IOSurface et VideoToolbox sous macOS.
Le profil commun ne construit pas à lui seul ces deux cibles.

## Compiler sous Windows

Utiliser le terminal **MSYS2 MINGW64**, à la racine de `nnBroadcastEdition-9`.
Sur un poste neuf, lancer d’abord `./build-msys-install-msys2.ps1` dans PowerShell
administrateur puis `./build-msys-install-dependencies.sh` dans MINGW64.

1. Préparer les bibliothèques statiques avec `./build-msys-prepare-basis-universal.sh` et
   `./build-msys-prepare-bink2sdk.sh`. Le BC7, le BC6H et Zstandard viennent de Basis Universal.
2. Pour installer x265 4.4 avec alpha en 8/10/12 bits, lancer
   `./build-msys-prepare-x265-with-alpha.sh`. Ce script installe x265 dans `/mingw64`.
3. Préparer les options matérielles et les shaders selon le poste. Le script de build
   active les composants dont il trouve les en-têtes et bibliothèques.

```bash
./build-msys-prepare-decklinksdk.sh
./build-msys-prepare-ndisdk.sh "/chemin/vers/NDI 6 SDK"
./build-msys-prepare-rtxvideosdk.sh "/chemin/vers/RTX Video SDK"
./build-msys-prepare-shaders.sh
```

Compiler puis tester sans déploiement. La commande de compilation recrée `build/`.

```bash
printf 'n\n' | ./build-msys-shared.sh
python nnWork/test-broadcast.py build/bin
```

Les tests créent des mires temporaires et mesurent le canal alpha décodé de Hap,
KTX2, HEVC et VP8/VP9. Ils contrôlent aussi les FourCC, la dynamique HDR du BC6H,
les mipmaps, la compression Zstandard et la proportion d’affichage KTX2.
Ils ne sollicitent ni le réseau NDI ni une sortie SDI.

## Préparer un dossier portable

Les exécutables FFmpeg et leurs DLL sont dans `build/bin`. Pour y associer mpv,
lancer `./build-msys-copy-with-dlls-shared.sh` sans argument et accepter la
recompilation de mpv. Le script utilise le projet `/c/ff/mpv` (variable `MPV_SRC`)
et construit le lecteur dans `build/mpv/`. Les propositions de
copie vers les applications peuvent être refusées.

Pour copier les binaires déjà compilés vers un dossier de test existant, utiliser
`./build-msys-copy-with-dlls-shared.sh /chemin/vers/dossier`. Le lecteur lié à
`avcodec-62.dll` reste réservé à la branche 8. La branche 9 utilise `avcodec-63.dll`.

### Fichiers de compilation pour AdFlocon

Quand la destination choisie correspond à `FLOCON_DIR` (par défaut
`/c/AD/AdFlocon/libs/ffmpeg/win64`), la copie vérifie les bibliothèques d’import
des sept familles FFmpeg avec `dlltool`. Elle place les en-têtes dans
`thirdparty/ffmpeg/win64/include`, les `.lib` dans `bin` et les `.dll.a` dans `lib`
sous ce même répertoire `win64`. Tous proviennent de `FFMPEG_PREFIX`.

Si `MPV_INSTALL_DIR` (par défaut `build/mpv/install`) contient les en-têtes et
`libmpv.dll.a`, le script les copie dans `thirdparty/mpv/win64` pour AdPlayer.
Le lecteur actuel reste `mpv.exe`. Le script laisse `libmpv-2.dll` dans le build.

Pour tester les deux exports dans une copie isolée depuis MSYS2 MINGW64,
après la compilation des deux projets, utiliser un dossier temporaire.

```bash
test_root=$(mktemp -d)
runtime="$test_root/libs/ffmpeg/win64"
mkdir -p "$runtime"
FLOCON_DIR="$runtime" ./build-msys-copy-with-dlls-shared.sh "$runtime"
ls "$test_root/thirdparty"
```

## What changed
- HAP: fixed HapQ YCoCg transform, added HapA (alpha-only), added HapR (BC7), added HapH (BC6H HDR encode/decode), and rebuilt HapM (Hap Q Alpha) multi-texture/chunk headers to match the spec. Quality via `-bc7_quality` (HapR) / `-bc6_quality` (HapH), both 0..4. BC7/BC6H now encoded through basis_universal. See [HAP.md](HAP.md).
- libvpx-vp9: upstream 8.1 advertises experimental alpha formats (yuva422p, yuva444p, gbrap, 10/12-bit alpha) that the encoder then refuses without `-strict experimental`; the automatic pixel format selection picked them for RGBA / 4:4:4 alpha sources (e.g. after `sr_rtx`) and failed. `vp9_get_supported_config` in `libavcodec/libvpxenc.c` now hides them unless strict experimental, so auto-selection falls back to `yuva420p`.
- Toolchain: Snappy/HAP enabled plus libvfw32 and build utilities wired into the latest build scripts.
- Codecs kept: x264, x265, libvpx, vorbis/opus/lame, plus the usual FFmpeg stack.

## HAP formats (quick map)
| HAP format     | Texture compression                                     | FourCC | Bits                     |
|----------------|---------------------------------------------------------|--------|--------------------------|
| HAP            | BC1 (DXT1)                                              | Hap1   | 8-bit RGB                |
| HAP Alpha      | BC3 (DXT5)                                              | Hap5   | 8-bit RGBA               |
| HAP Q          | Scaled YCoCg DXT5 (BC3 with color transform)            | HapY   | 8-bit RGB                |
| HAP Q Alpha    | Scaled YCoCg DXT5 (BC3) + BC4 (separate alpha)          | HapM   | 8-bit RGBA               |
| HAP Alpha-Only | BC4 (alpha only)                                        | HapA   | 8-bit A                  |
| HAP R          | BC7 (BPTC)                                              | Hap7   | 8-bit RGBA               |
| HAP HDR        | BC6U/BC6S (BPTC float, unsigned/signed)                 | HapH   | 16-bit half-float RGB    |

## Détails des formats

Les exemples d’utilisation et les réglages de qualité figurent dans [HAP.md](HAP.md).
[PLAN.md](PLAN.md) retrace les choix d’implémentation antérieurs à cette version.
