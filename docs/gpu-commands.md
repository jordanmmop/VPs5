# Processeur de commandes graphiques expérimental (v0.8)

Premier pas vers le GPU : les programmes de test x86-64 écrivent des **commandes graphiques** dans un tampon
en mémoire invitée et le **soumettent** ; un **processeur de commandes** les exécute par un **rendu logiciel
de référence** et par **Vulkan**, et les images sont **comparées pixel à pixel**.

Ce que cela **n'est pas** : l'émulation du GPU de la PS5. Le format de commandes (« PVG ») est **inventé pour
le projet** ; il ne reprend ni le format de paquets des GPU AMD, ni leurs registres, ni aucune donnée de la
PS5. Il ne suit que des principes publics et généraux des GPU : tampon de paquets écrit par le processeur
puis soumis, surfaces, triangles en virgule fixe, règle de remplissage.

## 1. Soumission (ABI de test v3, appel 16)

`gpu_submit(adresse, octets)` exécute le tampon `[adresse, adresse + octets)` (multiple de 4, au plus
16 Mio) et rend `0` ou un code d'erreur : `-22` paquet invalide, `-14` adresse illisible ou non inscriptible,
`-12` mémoire des surfaces épuisée, `-5` échec du moteur graphique, `-38` aucun processeur de commandes.
La soumission est **synchrone** (le thread invité attend la fin) et les soumissions de plusieurs threads
sont **sérialisées**. Le processeur lit et écrit la mémoire invitée avec les droits de l'invité (lecture :
R, écriture : W ; jamais de MMIO). Côté programme : `tests/x86/src/ps5v_gpu.h`.

## 2. Format PVG (`src/gpu/GpuCommands.h`)

Mots de 32 bits petit-boutistes. Chaque paquet : un en-tête (bits 31–24 : code, bits 23–0 : nombre de mots
qui suivent) puis ses mots.

| Code | Paquet | Mots | Effet |
|---|---|---|---|
| `0x00` | NOP | quelconques | ignoré |
| `0x01` | CREATE_SURFACE | id, largeur, hauteur | surface RGBA8 remplie de 0 ; id 0 à 15, 1 à 2048 pixels de côté, 64 Mio au total |
| `0x02` | CLEAR | id, x, y, l, h, couleur | remplit le rectangle |
| `0x03` | COPY | src, x, y, l, h, dst, dx, dy | copie un rectangle (chevauchement dans une même surface refusé) |
| `0x04` | UPLOAD | id, x, y, l, h, adresse (2 mots), pas | mémoire invitée → surface |
| `0x05` | DOWNLOAD | id, x, y, l, h, adresse (2 mots), pas | surface → mémoire invitée |
| `0x06` | DRAW | id, couleur (0 aplat, 1 interpolée), nombre, adresse (2 mots) | nombre / 3 triangles |
| `0x07`–`0x09` | LOAD_PROGRAM, DRAW_PROGRAM, PRESENT | voir [gpu-shaders.md](gpu-shaders.md) | shaders de pixels, textures, présentation (v0.9) |
| `0x0A` | LOAD_RDNA | numéro, options, code machine | programme en code RDNA 2 (gfx1030), voir [gpu-rdna.md](gpu-rdna.md) (v0.10) |
| `0x0B` | LOAD_RDNA_CS | numéro, options (bits 15..8 : FLOAT_MODE, bits 23..16 : LDS en granules de 512 octets), code machine | shader de calcul RDNA 2, voir [gpu-rdna.md](gpu-rdna.md) §9 (v0.11) |
| `0x0C` | DISPATCH_RDNA | programme, groupes x / y / z, fils par groupe x / y / z, tampons 0 à 3 (surface, ou `0xFFFFFFFF`) | lance un shader de calcul ; 1 à 1 024 fils par groupe, 1 à 65 535 groupes par dimension, 2²⁴ fils au plus ; opérations entre voies : groupe d'une seule vague (v0.11) |
| `0x0D` | LOAD_RDNA_VS | numéro, options (bits 15..8 : FLOAT_MODE), code machine | shader de sommets RDNA 2 (lit des tampons, exporte `pos0` et des paramètres), voir [gpu-rdna.md](gpu-rdna.md) §10 (v0.12) |
| `0x0E` | LOAD_RDNA_PS | numéro, options (bits 15..8 : FLOAT_MODE, bits 31..16 : entrées `SPI_PS_INPUT_ADDR`), code machine | shader de pixels RDNA 2 à interpolation (`v_interp_*`) et export `mrt0` (v0.12) |
| `0x0F` | DRAW_RDNA | surface, shader de sommets, shader de pixels, nombre de sommets, tampons 0 à 3, textures 0 à 3, 8 constantes (20 mots) | nombre / 3 triangles (sommets 0 à nombre − 1), 8 bits de sous-pixel ; cible comparée avec tolérance en mode compare (v0.12) ; triangles découpés contre les plans proche et lointain depuis la v0.13, en x et y (bande de garde) depuis la v0.14 |
| `0x10` | DRAW_RDNA_3D | surface, profondeur, shader de sommets, shader de pixels, nombre, indices, décalage des indices, état, tampons 0 à 3, textures 0 à 3, 8 constantes (24 mots) | DRAW_RDNA avec tampon d'indices 16 / 32 bits, surface de profondeur (`float32` par pixel), état : bit 0 indices 32 bits, 1 test, 2 écriture, 6..4 comparaison (`VkCompareOp`), 8 mélange (alpha source) ; profondeur comparée en float (ulp) en mode compare (v0.13, [gpu-rdna.md](gpu-rdna.md) §11) ; depuis la v0.14, bit 9 élimine les faces avant, 10 les faces arrière, 11 face avant dans le sens horaire ([gpu-rdna.md](gpu-rdna.md) §12) |
| `0x11` | DRAW_RDNA_MRT | cibles 0 à 7, profondeur, shader de sommets, shader de pixels, nombre, indices, décalage des indices, état, tampons 0 à 3, textures 0 à 3, 8 constantes (31 mots) | DRAW_RDNA_3D avec jusqu'à 8 cibles de couleur (`0xFFFFFFFF` = non liée) : la cible k reçoit l'export `mrtk` ; cibles distinctes, de même taille, toutes exportées par le shader ; un shader qui exporte `mrtz` écrit la profondeur (test après le shader) ; chaque cible comparée en mode compare (v0.14, [gpu-rdna.md](gpu-rdna.md) §12) |

**Mot de texture** des trois paquets `DRAW_RDNA*` (v0.15, [gpu-rdna.md](gpu-rdna.md) §13.2) : bits 7..0 =
surface, bit 8 = filtre bilinéaire (sinon au plus proche), bits 10..9 = adressage de u, bits 12..11 = adressage
de v (0 répétition, 1 bord, 2 miroir ; 3 refusé) ; depuis la v0.16 ([gpu-rdna.md](gpu-rdna.md) §15.2), bit 13 =
filtrage linéaire entre niveaux (sinon le niveau le plus proche), bits 17..14 = nombre de niveaux − 1 (1 à 16,
empilés dans la surface : une chaîne qui ne remplit pas exactement la surface, ou plus de niveaux que
⌊log2(max(L, H))⌋ + 1 pour un niveau 0 de L × H, est refusée) ; bits 31..18 à 0 (sinon refus) ;
`0xFFFFFFFF` = pas de texture. C'est l'échantillonneur que lit `image_sample` ; `image_load` l'ignore. Un mot de la v0.14 (surface seule) ou de la v0.15 (bits 12..8) garde son sens : un seul niveau.

- Pixel et couleur : 4 octets R, G, B, A. Pas de mélange : les pixels sont remplacés.
- Sommet (12 octets) : x, y en **virgule fixe 28.4** (1/16 de pixel, y vers le bas), dans [-2048, 2048)
  pixels, puis sa couleur. En aplat, chaque triangle prend la couleur de son **premier sommet**.
- **Couverture** : un pixel est dessiné si son **centre** est dans le triangle ; un centre exactement sur une
  arête appartient au triangle seulement pour une arête **haute** (horizontale, triangle en dessous) ou
  **gauche** (triangle à sa droite) : règle « haut-gauche ». Deux triangles qui partagent une arête ne
  dessinent donc jamais deux fois le même pixel et n'en oublient aucun. Triangles dégénérés : rien.
- Couleur interpolée : moyenne des couleurs des sommets pondérée par les coordonnées barycentriques du
  centre, arrondie au plus proche (moitiés vers le haut).
- Les paquets s'exécutent dans l'ordre ; le **premier paquet invalide arrête la soumission** avec un message
  explicite (code, octet du paquet, raison) ; les paquets précédents ont été exécutés. Tout ce qui sort du
  format est refusé : code inconnu, paquet tronqué, mauvais nombre de mots, surface inexistante ou déjà
  créée, rectangle vide ou hors de la surface, sommet hors limites, nombre de sommets qui n'est pas un
  multiple de 3, mode de couleur inconnu, pas de ligne trop petit.

## 3. Deux exécutants

- **Référence logicielle** (`src/gpu/SoftwareGpu`) : définit ce que veulent dire les commandes, en
  arithmétique entière exacte (fonctions d'arête sur des entiers 64 bits, centres de pixels en 1/16).
- **Vulkan** (`src/gpu/VulkanGpu`) : sans fenêtre ni extension de surface, chargeur Vulkan ouvert à
  l'exécution comme le reste de PS5 Virtual ; une image RGBA8 par surface, une passe de rendu, deux pipelines
  (aplat : `flat`, interpolé), copies et transferts par tampon. GPU matériel préféré ; `PS5V_GPU_DEVICE=<n>`
  pour en choisir un autre. Pour que les sommets gardent **exactement** leur position au 1/16 de pixel, la
  zone d'affichage est (-2048, -2048, 4096, 4096) et le shader de sommets divise par 2048 (puissance de 2) :
  aucune erreur d'arrondi, aucun découpage (tous les sommets sont dans le volume visible). Shaders GLSL
  dans `src/gpu/shaders`, SPIR-V embarqué (`scripts/compile-shaders.sh`).
- La **couverture** et l'**interpolation** de Vulkan sont celles du pilote : elles sont **comparées** à la
  référence, pas supposées identiques.

Modes (`ps5v-cli x86run --gpu reference|vulkan|compare`, liste « GPU » de la page Analyse x86-64) :
référence (défaut, toujours disponible, déterministe), Vulkan seul, ou les deux avec **comparaison de toutes
les surfaces pixel à pixel après chaque soumission** (l'invité reçoit alors les pixels de la référence).
`--gpu-dump DIR` enregistre chaque surface en PNG (et, en mode compare, une image des écarts en rouge).

## 4. Validation

| Vérification | Résultat |
|---|---|
| Programme `gpu` (x86-64, statique et PIE) : 610 triangles, damier téléversé, copie, relectures, deux threads qui soumettent en même temps, trois refus volontaires | sortie identique en référence, Vulkan et compare ; dans les 3 modes d'ordonnancement, avec et sans code traduit |
| Sortie attendue recalculée **indépendamment** (`scripts/x86-test-outputs.py gpu` : rastériseur Python écrit à partir du format, générateur, empreintes FNV) | identique à l'émulateur |
| Mode compare sur le programme `gpu` | 8 comparaisons, 1 062 656 pixels, **0 différent** (dégradé compris sur ce pilote) |
| 400 scènes aléatoires en aplat (`PS5V_GPU_SCENES=400`) : effacements, téléversements, copies entre surfaces, triangles dont beaucoup de sommets sur des centres ou des coins de pixels, surfaces 256×256, 320×180, 67×131 | **52 765 200 pixels comparés, tous identiques** |
| Les mêmes scènes avec couleurs interpolées | 3 554 pixels sur 52 765 200 diffèrent, d'**un pas au plus** (arrondi du flottant du pilote) |
| Règle de remplissage : maillages déformés aléatoirement (20 essais) | chaque pixel couvert exactement une fois |
| Contre-épreuve : règle inversée (« bas-droite ») dans la référence | la comparaison avec Vulkan échoue aussitôt |
| Refus explicites (15 cas) et PNG relus par Python (CRC, zlib) | conformes |
| Soumissions concurrentes : programme `gpu` répété sur 2, 4 et 8 cœurs libres (dont 30 fois en mode compare) | 90 exécutions, sortie toujours identique |

Pilote utilisé pour ces mesures : **llvmpipe** (Mesa, Vulkan sur le processeur) dans le conteneur de
développement. Sur une carte graphique réelle (NVIDIA, AMD, Intel), les comparaisons n'ont **pas** été
faites : c'est précisément ce que le mode `compare` permet de vérifier.

## 5. Mesures (Release, Xeon 2,3 GHz, 4 threads ; Vulkan = llvmpipe)

| Charge | Référence logicielle | Vulkan (llvmpipe) |
|---|---|---|
| 100 000 petits triangles (512×512), aplat | 0,024 s (4,1 M triangles/s) | 0,048 s (2,1 M triangles/s) |
| 100 000 petits triangles, interpolés | 0,031 s | 0,055 s |
| 2 000 grands triangles (1024×1024, 287 M pixels), aplat | 1,56 s (184 M pixels/s) | 0,025 s (11,7 G pixels/s) |
| 2 000 grands triangles, interpolés | 4,01 s (72 M pixels/s) | 0,035 s (8,3 G pixels/s) |
| 100 × (effacer + copier) 1024×1024 | 0,082 s (2,5 G pixels/s) | 0,049 s (4,3 G pixels/s) |

La référence est volontairement simple (un calcul exact par pixel) : elle sert à juger, pas à aller vite.
Vulkan, même sur le processeur, est 64 fois plus rapide sur les grands triangles ; sur de petits triangles,
son coût par triangle domine.

## 6. Limites

- Pas de mélange (blending), de profondeur ni d'antialiasing. Shaders de pixels, textures et présentation :
  ajoutés en v0.9 ([gpu-shaders.md](gpu-shaders.md)).
- Soumission synchrone, sans file ni barrière ; une seule file Vulkan ; barrière mémoire complète entre
  deux commandes (simple et sûr, pas optimisé).
- Exécution native (`--native`) : l'appel 16 n'y est pas pris en charge (le programme `gpu` utilise aussi
  des threads, refusés en natif).
- Comparaisons faites sur llvmpipe seulement ; chemin Windows du moteur Vulkan compilé (MinGW), non exécuté.
