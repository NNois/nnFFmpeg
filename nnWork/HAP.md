# HAP dans FFmpeg

Codec HAP (textures GPU-ready, décodage temps réel) — encodeur `hap` amélioré
dans cette build : ajout de Hap R (BC7), Hap HDR (BC6H), Hap Alpha-Only, Hap M,
et correction de la transformation YCoCg de Hap Q.

> BC7 (Hap R) et BC6H (Hap H) sont encodés via **basis_universal**
> (voir [BASIS_UNIVERSAL.md](BASIS_UNIVERSAL.md)), lié statiquement.
> La seconde passe de compression utilise **Snappy** (`--enable-libsnappy`).

Vérifier :
```bash
ffmpeg -hide_banner -h encoder=hap
ffmpeg -hide_banner -encoders | grep hap
```

---

## Variantes (`-format`)

| `-format`   | Nom          | Compression texture              | FourCC | Entrée         |
|-------------|--------------|----------------------------------|--------|----------------|
| `hap`       | Hap 1        | BC1 (DXT1)                       | `Hap1` | RGB            |
| `hap_alpha` | Hap Alpha    | BC3 (DXT5)                       | `Hap5` | RGBA           |
| `hap_q`     | Hap Q        | YCoCg scaled DXT5 (BC3)          | `HapY` | RGB            |
| `hap_m`     | Hap Q Alpha  | YCoCg DXT5 + BC4 (alpha séparé)  | `HapM` | RGBA           |
| `hap_a`     | Hap Alpha-Only | BC4 (alpha seul)               | `HapA` | (canal alpha)  |
| `hap_r`     | Hap R        | BC7 (BPTC)                      | `Hap7` | RGBA           |
| `hap_h`     | Hap HDR      | BC6H (BPTC float, unsigned)     | `HapH` | RGB half-float |

Le conteneur habituel est MOV/MP4 (`.mov`).

---

## Options d'encodage

| Option | Déf. | Portée | Description |
|--------|------|--------|-------------|
| `-format` | `hap` | — | Variante (table ci-dessus). |
| `-bc7_quality` | 3 | Hap R | Qualité BC7, `0`..`4` (0 = rapide, 4 = lent/meilleur). |
| `-bc6_quality` | 2 | Hap H | Qualité BC6H, `0`..`4`. |
| `-chunks` | 1 | toutes | Découpe en N chunks pour décodage multi-thread. |
| `-compressor` | `snappy` | toutes | 2ᵉ passe : `snappy` ou `none`. |

**Formats d’entrée** — Les variantes SDR utilisent `rgba`. HapA prend le canal
alpha de `rgba` ou un masque `gray` à un octet par pixel. HapH accepte les formats
flottants `gbrpf32`, `gbrapf32`, `gbrpf16`, `gbrapf16` et `rgbf16`. Garder les
valeurs flottantes de la source pour préserver les hautes lumières au-delà de 1.

---

## Exemples

### Hap 1 (base, plus léger)
```bash
ffmpeg -i in.mov -c:v hap -format hap out_hap1.mov
```

### Hap Q (meilleure qualité couleur)
```bash
ffmpeg -i in.mov -c:v hap -format hap_q out_hapq.mov
```

### Hap Alpha / Hap M (avec alpha)
```bash
ffmpeg -i in_rgba.mov -vf "format=rgba" -c:v hap -format hap_alpha out_hap5.mov
ffmpeg -i in_rgba.mov -vf "format=rgba" -c:v hap -format hap_m     out_hapm.mov
```

### Hap R (BC7, haute qualité)
```bash
ffmpeg -i in.mov -vf "format=rgba" -c:v hap -format hap_r -bc7_quality 4 out_hap7.mov
```

### Hap HDR (BC6H, half-float)
```bash
ffmpeg -i in_hdr.exr -vf "format=rgbf16" -c:v hap -format hap_h -bc6_quality 3 out_haph.mov
```

### Multi-chunk (décodage parallèle côté lecteur)
```bash
ffmpeg -i in.mov -c:v hap -format hap_q -chunks 4 out.mov
```

---

## Décodage

Le décodeur `hap` gère toutes les variantes (Hap1/5/Y/M/A/7/H). Exemple :
```bash
ffmpeg -i out_hap7.mov -pix_fmt rgba frame_%04d.png
```
`HapH` se décode en `rgbf16` (RGB demi-précision).

---

## Notes

- **Hap R / BC7** — Le décodeur accepte les modes 0 à 7.
- **Hap R, alpha d'un bloc opaque = 255 exactement** (27 novembre 2026) : aux
  qualités 3 et 4, basis_universal (`cPackBC7FlagPBitOptMode6`) laissait un alpha
  de 254 sur une partie des blocs opaques — 28,6 % des pixels d'une photo opaque
  en qualité 3 (le défaut), de petits blocs pas tout à fait pleins dans la clé.
  `hap_bc7_encode_block` remet les bits de parité alpha de ces blocs à 1
  (`libavcodec/bc7opaque.h`, partagé avec l'encodeur `ktx2` — voir
  [KTX2.md](KTX2.md)). Les films déjà encodés ne sont pas réencodés.
- **Hap Q** : la transformation YCoCg (scaled) a été corrigée dans cette build.
- **Hap M** = « Hap Q Alpha » (multi-texture : YCoCg DXT5 + BC4 alpha), headers
  chunk conformes à la spec.
- Détails d'implémentation et checklist : voir [README.md](README.md) et
  [PLAN.md](PLAN.md).
