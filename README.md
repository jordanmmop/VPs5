# PS5 Virtual

Projet expérimental dont l'objectif **à long terme** est l'émulation de la PlayStation 5 sous Windows 10/11.

> **État réel (v0.17.0)** : aucun logiciel PS5 ne peut être exécuté. Cette version fournit l'infrastructure
> d'émulation — mémoire virtuelle 64 bits, processeur pédagogique, interruptions, ordonnanceur, rendu
> Vulkan, manettes, diagnostic, tests — validée sur une **machine expérimentale** inventée pour le projet
> (processeur **PVX-1**), un **chargeur ELF64**, un **désassembleur x86-64** et un **interpréteur x86-64
> d'un sous-ensemble d'instructions** qui exécute les programmes x86-64 de test du projet, y compris
> multi-threads sur plusieurs cœurs, avec une couche système minimale (ABI de test inventée pour le projet,
> pas celle de la PS5) et une **recompilation dynamique expérimentale** des blocs fréquents, y compris le
> code vectoriel AVX2/FMA, les divisions et les retours (×4 à ×46 sur les programmes de test, mesuré), et un
> **processeur de commandes graphiques expérimental** (format inventé pour le projet) exécuté par un rendu
> logiciel de référence et par Vulkan, avec des **shaders de pixels programmables** (jeu d'instructions
> inventé, avec branches et boucles, interprété et traduit en SPIR-V), un **sous-ensemble de l'ISA RDNA 2
> publiée par AMD** (gfx1030) exécuté sur des shaders de pixels et de **calcul** (tampons, mémoire partagée,
> barrières, opérations entre voies) et un **pipeline graphique** (shaders de sommets qui lisent des tampons,
> interpolation `v_interp_*`, exports de position, de paramètres et de couleur ; en v0.13 découpage contre les
> plans proche et lointain, dessin indexé, tampon de profondeur et mélange ; en v0.14 découpage en x et y,
> élimination des faces, 8 cibles de couleur et profondeur écrite par le shader ; en v0.15 rendu de référence
> par tuiles sur plusieurs threads et échantillonnage des textures `image_sample` ; en v0.16 quads 2 × 2 avec
> voies auxiliaires, mipmaps, niveau de détail implicite, `image_sample_b` et interprète pré-décodé ; en v0.17
> rastérisation plus rapide aux images inchangées, échanges entre les voies d'un quad `DPP quad_perm` /
> `ds_swizzle_b32` et `image_sample_d`) écrits pour le projet et compilés par LLVM, des textures et un
> affichage dans la fenêtre, images comparées pixel à pixel. PVX-1 n'est **pas** le
> processeur de la PS5, et aucun shader PS5 n'est utilisé.
> L'inventaire honnête des fonctionnalités est dans l'application (page « Fonctionnalités »),
> dans `ps5v-cli features` et dans [docs/limitations.md](docs/limitations.md).

## Ce qui fonctionne réellement

| Composant | État | Vérification |
|---|---|---|
| Mémoire invitée paginée 47 bits (4 Kio, R/W/X, MMIO, page 0 piégée) | Implémenté | tests unitaires |
| CPU pédagogique PVX-1 (64 instructions, 16 registres 64 bits, exceptions vectorisées) | Implémenté | tests unitaires + programmes homebrew |
| **Multi-cœurs invité (1 à 8 cœurs), un thread hôte par cœur, instructions atomiques** | Implémenté | tests SMP + programmes homebrew sur 1 et 4 cœurs |
| **Profil matériel automatique** (vitesse mesurée, cœurs, RAM, GPU) | Implémenté | tests unitaires |
| **Réglage des threads hôte** (priorité, économie d'énergie, cœurs performants), RAM (pages larges, verrouillage), choix du GPU | Expérimental | exécuté sous Linux ; chemins Windows compilés, non exécutés |
| Assembleur / désassembleur PVX-1, format binaire `.pvx` | Implémenté | tests unitaires |
| Contrôleur d'interruptions, minuteur, VSync, console, framebuffer 320×180, registres manette | Implémenté | tests d'intégration |
| Ordonnanceur à événements discrets cadencé par les cycles invités | Implémenté | tests unitaires |
| Exécution multi-thread cadencée sur une fréquence cible, pause, pas à pas | Implémenté | tests d'intégration |
| Journalisation (console, fichier, tampon), configuration INI | Implémenté | tests unitaires |
| Interface Qt 6 (11 pages + configuration), mesures réelles CPU / mémoire / fréquence / rendu | Implémenté | captures automatisées |
| Rendu Vulkan (`QVulkanWindow`) avec temps GPU par requêtes timestamp, repli logiciel | Expérimental | validé sur Vulkan logiciel (llvmpipe) uniquement |
| Manettes via SDL3 (Xbox, DualSense…), clavier comme manette | Expérimental | aucune manette physique testée |
| **Chargeur ELF64 x86-64** (non chiffré, statique ou PIE ; refus explicite des fichiers chiffrés/signés) | Implémenté | tests unitaires + CLI |
| **Désassembleur x86-64** (Zydis 4.1.1), page « Analyse x86-64 » | Implémenté | 1 870 instructions comparées à `llvm-objdump` |
| **Interpréteur x86-64** (230 mnémoniques : entiers, BMI, AVX/AVX2/FMA, atomiques ; instruction hors sous-ensemble → erreur explicite) | Implémenté | programmes de test : sorties exactes ; 397 formes comparées au processeur réel |
| **Couche système x86-64** (mémoire dynamique, horloge, TLS, threads, futex) et **threads sur 1 à 8 cœurs** | Implémenté | sorties exactes sur toutes les configurations ; interblocage détecté |
| **Processeur de commandes graphiques** (format PVG inventé : surfaces, effacer, copier, téléverser, relire, triangles ; référence logicielle exacte et Vulkan sans fenêtre) | Expérimental | images Vulkan et référence identiques pixel à pixel en aplat (52,8 M pixels, llvmpipe), écart ≤ 1 en interpolé ; sortie recalculée en Python |
| **Shaders de pixels** (jeu d'instructions PVS inventé : entiers, flottants, textures, DISCARD, REP ; **branches et boucles** en v0.10) interprétés et **traduits en SPIR-V**, présentation dans la fenêtre | Expérimental | llvmpipe : chaque instruction identique bit à bit, programmes aléatoires identiques (entiers ; flottants sans division, racine ni interpolation), avec ou sans branches ; écart mesuré sinon ; sorties de `shaders` et `rdna` recalculées en Python |
| **Sous-ensemble RDNA 2 (gfx1030)** : décodeur, interprète par vagues de 32 voies (EXEC, VCC, SCC), traduction en SPIR-V ; shaders écrits pour le projet, compilés par LLVM | Expérimental | décodage identique à `llvm-objdump` (4 586 + 462 instructions) ; 7 shaders identiques au modèle de leur source et à Vulkan ; programmes aléatoires du sous-ensemble identiques à Vulkan (llvmpipe) ; non vérifié sur un vrai GPU RDNA 2 |
| **Shaders de calcul RDNA 2** (v0.11) : tampons, LDS, barrières, atomiques, DPP / `v_readlane` / `v_permlane` / ballot ; groupes de vagues ; traduits en shaders de calcul Vulkan (modèles « voie » et « vague ») | Expérimental | 6 shaders identiques au modèle de leur source et à Vulkan ; programmes aléatoires en vagues identiques à Vulkan ; programme `compute` recalculé en Python ; opérations entre voies limitées aux groupes d'une vague |
| **Pipeline graphique RDNA 2** (v0.12) : shaders de sommets (tampons, `exp pos0` / `param`), interpolation `v_interp_*`, export `mrt0` ; rastérisation à 8 bits de sous-pixel ; traduits en shaders de sommets et de pixels Vulkan | Expérimental | 6 shaders identiques au modèle de leur source ; couverture identique à Vulkan ; couleurs identiques à w = 1, ±1 en perspective ; écart d'interpolation mesuré (1,46 ulp en moyenne à w = 1) ; programme `graphics` recalculé en Python |
| **Scènes 3D RDNA 2** (v0.13) : découpage contre les plans proche et lointain, dessin indexé 16 / 32 bits, tampon de profondeur `float32` (test, écriture, 8 comparaisons), mélange par l'alpha exporté ; Vulkan : profondeur `D32_SFLOAT`, indices lus par le shader de sommets, statistiques de découpage | Expérimental | référence identique à un modèle C++ et au calcul Python du programme `scene3d` (couleur, profondeur, triangles découpés : 304, dont 76 découpés en 118) ; Vulkan (llvmpipe) : couleurs à ±1, profondeur mesurée (547 ulp en moyenne, 1,57 contre les positions non accrochées), découpage identique triangle par triangle dans le cône de vue |
| **Faces, bande de garde, cibles multiples** (v0.14) : rejet et découpage en x et y (bande de garde ou plans de la vue, règle de llvmpipe), élimination des faces avant / arrière, paquet `DRAW_RDNA_MRT` (8 cibles), profondeur écrite par le shader (`mrtz`, test après le shader, NaN → 0, bornée) ; Vulkan : passes à plusieurs cibles, `cullMode`, `FragDepth` | Expérimental | référence identique au modèle C++ et au calcul Python du programme `gbuffer` ; primitives en sortie du découpage égales à celles de Vulkan (llvmpipe) **partout** : 466 dessins sur 466, 495 sur 495 avec élimination ; couleurs à ±2 ; débit du rendu de référence mesuré (3,6 à 7,4 M pixels/s à 1280 × 720, un thread) ; bande de garde du matériel non vérifiée |
| **Tuiles et échantillonnage** (v0.15) : rendu de référence par tuiles d'écran sur plusieurs threads hôtes (vagues regroupant plusieurs sous-triangles), `image_sample` / `_l` / `_lz` et `s_wqm_b32` (au plus proche ou bilinéaire ; répétition, bord ou miroir ; un seul niveau), échantillonneur porté par le mot de texture ; Vulkan : un `VkSampler` par état | Expérimental | images identiques au bit près de 1 à 8 threads (100 images) ; de 1 à 4 threads : ×3,38 à ×3,98 en 1280 × 720 (4 threads matériels), rien en 64 × 48 (une seule tuile) ; ×3,72 à ×4,60 plus rapide que la v0.14 en 1280 × 720 ; échantillonnage identique à un modèle C++ et au calcul Python du programme `sampling` ; Vulkan (llvmpipe) : au plus proche identique sauf en miroir sur les bords exacts des texels, bilinéaire à ±1 |
| **Quads, mipmaps et interprète pré-décodé** (v0.16) : instructions vectorielles fréquentes pré-décodées au chargement ; vagues de pixels formées de quads 2 × 2 avec voies auxiliaires (actives après `s_wqm_b32`) ; textures jusqu'à 16 niveaux empilés dans une surface, niveau de détail implicite calculé sur chaque quad, niveau le plus proche ou linéaire entre niveaux, `image_sample_b` ; Vulkan : `VkImage` à plusieurs niveaux | Expérimental | 36 dessins pré-décodés identiques au bit près au chemin générique ; gain ×1,19 à ×1,44 en 64 × 48 et ×1,23 à ×1,72 en 1280 × 720 (un thread) ; quads : ×1,14 à ×1,41 du temps en 64 × 48, ×0,83 à ×1,04 en 1280 × 720 ; mipmaps identiques à un modèle C++ et au calcul Python du programme `mipmaps` ; Vulkan (llvmpipe) : même niveau sauf aux seuils exacts k + 0,5, position entre niveaux à 0,047 de λ au plus |
| **Rastérisation plus rapide, échanges dans les quads, dérivées données** (v0.17) : rangées de quads bornées en entiers, vagues compactes sans voies auxiliaires pour les shaders qui ne voient pas leurs quads, première passe sur plusieurs threads ; `DPP quad_perm` et `ds_swizzle_b32` en mode quad dans les shaders de pixels (mode exact et quad entier), traduits par `OpGroupNonUniformQuadBroadcast` (Vulkan 1.1) ; `image_sample_d` traduit par `Grad` ; échanges qui traversent les quads et branchements refusés | Expérimental | 144 images du banc identiques au bit près à la v0.16 ; gain ×1,23 à ×1,93 en 64 × 48 et ×1,27 à ×1,76 en 1280 × 720 sur un thread (×1,53 à ×2,20 et ×1,21 à ×1,63 sur 4) ; dérivées identiques à un modèle C++ et au calcul Python du programme `derivatives` ; llvmpipe : dérivées fines et mode exact identiques au bit près, `image_sample_d` à 2 près ; 14 contre-épreuves C++ sur 15 (la quinzième équivalente) et 7 Python détectées ; `image_sample_c` non fait |
| **Recompilation dynamique des blocs x86-64** (code hôte ré-encodé, vectoriel AVX2/FMA, division, cibles indirectes, TLB logicielle, blocs chaînés, W^X) | Expérimental | identique à l'interpréteur (programmes complets, mémoire comprise) ; 385 formes comparées au processeur réel ; ×29 sur `benchmark`, ×21 sur `vector` |
| Exécution native des programmes de test (référence et mesures, sans isolation) | Expérimental | Linux ; chemin Windows compilé, non exécuté |
| Logiciel PS5 : environnement système, GPU RDNA 2, audio, SSD | **Absent** | — |

**Validation Windows** : le code Windows (API Win32) compile sans avertissement pour Windows x64
(compilation croisée MinGW-w64), mais la compilation **MSVC + Qt** et l'exécution sous Windows 10/11
n'ont pas encore été vérifiées : le workflow CI prévu à cet effet ne démarre pas sur ce dépôt
(voir [docs/limitations.md](docs/limitations.md)). Signalez toute erreur de compilation MSVC.

## Prérequis (Windows 10 1809+ / Windows 11, x64)

| Outil | Version | Rôle |
|---|---|---|
| Visual Studio 2022 ou *Build Tools 2022* | charge « Développement Desktop en C++ » | compilateur MSVC (C++20) |
| CMake | ≥ 3.21 (inclus dans VS 2022) | configuration |
| Git | récent | téléchargement de GoogleTest / Vulkan-Headers |
| Qt | 6.4 minimum, **6.8 LTS recommandé** (`msvc2022_64`) | interface graphique |
| Pilote GPU avec Vulkan | 1.1+ | rendu Vulkan (sinon repli logiciel automatique) |
| Vulkan SDK | optionnel | couches de validation, recompilation des shaders |

Les dépendances suivantes sont **téléchargées automatiquement** par CMake (versions épinglées,
voir [docs/dependencies.md](docs/dependencies.md)) : SDL 3.4.18, GoogleTest 1.17.0, Vulkan-Headers 1.4.335,
Zydis 4.1.1.

### Étape 1 — analyser l'environnement

```powershell
powershell -ExecutionPolicy Bypass -File scripts\check-env.ps1
```

Le script vérifie Windows, MSVC (via `vswhere`), CMake, Ninja, Git, Qt 6, le chargeur Vulkan, le GPU,
le processeur et la mémoire, sans rien installer. Après compilation, `ps5v-cli sysinfo` complète
l'analyse (extensions x86 via CPUID, périphériques Vulkan, manettes SDL3).

### Installer Qt 6.8 (si absent)

Installateur officiel Qt (composant *MSVC 2022 64-bit*), ou en ligne de commande :

```powershell
pip install aqtinstall
aqt install-qt windows desktop 6.8.3 win64_msvc2022_64 -O C:\Qt
setx QT_ROOT_DIR C:\Qt\6.8.3\msvc2022_64
```

## Compiler

```powershell
# Depuis n'importe quel terminal (générateur Visual Studio 2022)
$env:QT_ROOT_DIR = "C:\Qt\6.8.3\msvc2022_64"
cmake --preset windows-vs2022
cmake --build --preset windows-vs2022-release --parallel
```

ou, en une commande (configuration + compilation + tests) :

```powershell
.\scripts\build-windows.ps1 -QtDir C:\Qt\6.8.3\msvc2022_64
```

Les exécutables sont produits dans `build\windows-vs2022\bin\Release\` : `PS5Virtual.exe` (interface),
`ps5v-cli.exe` (ligne de commande). Les DLL Qt y sont copiées automatiquement par `windeployqt`,
et les programmes de test dans `homebrew\`.

Options CMake utiles : `-DPS5V_BUILD_GUI=OFF` (sans Qt : cœur, CLI et tests uniquement),
`-DPS5V_WITH_VULKAN=OFF`, `-DPS5V_WITH_SDL3=OFF`, `-DPS5V_FETCH_DEPS=OFF`, `-DPS5V_WARNINGS_AS_ERRORS=ON`.

## Lancer les tests

```powershell
ctest --preset windows-vs2022-release            # 194 tests
ctest --preset windows-vs2022-release -L unit    # seulement les tests unitaires (labels : unit, integration, homebrew, cli)
```

## Utiliser

```powershell
build\windows-vs2022\bin\Release\PS5Virtual.exe
build\windows-vs2022\bin\Release\ps5v-cli.exe run tests\homebrew\fibonacci.pvxasm
build\windows-vs2022\bin\Release\ps5v-cli.exe run tests\homebrew\null_pointer_fault.pvxasm   # rapport de faute
build\windows-vs2022\bin\Release\ps5v-cli.exe bench        # vitesse mesurée de l'interpréteur
build\windows-vs2022\bin\Release\ps5v-cli.exe sysinfo      # CPU, extensions, Vulkan, manettes
build\windows-vs2022\bin\Release\ps5v-cli.exe features     # état réel des fonctionnalités
```

Analyse x86-64 (sans exécution, détails : [docs/elf-x86.md](docs/elf-x86.md)) :

```powershell
build\windows-vs2022\bin\Release\ps5v-cli.exe elf tests\x86\bin\relocations-pie.elf --load
build\windows-vs2022\bin\Release\ps5v-cli.exe x86dis tests\x86\bin\simd-static.elf
build\windows-vs2022\bin\Release\PS5Virtual.exe --analyze tests\x86\bin\hello-pie.elf
```

Exécution x86-64 (interpréteur ; détails, mesures et limites : [docs/x86-interpreter.md](docs/x86-interpreter.md)) :

```powershell
build\windows-vs2022\bin\Release\ps5v-cli.exe x86run tests\x86\bin\relocations-pie.elf
build\windows-vs2022\bin\Release\ps5v-cli.exe x86run tests\x86\bin\benchmark-static.elf --compare
```

`--compare` exécute aussi le programme directement sur le processeur (sans isolation : uniquement pour les
programmes de test du projet) et affiche les deux sorties, les temps et l'écart de vitesse.

La recompilation dynamique des blocs est active par défaut sur un hôte x86-64 (mesures et validation :
[docs/x86-performance.md](docs/x86-performance.md)) ; `--no-jit` exécute avec l'interpréteur seul et
`--jit-verify` exécute deux fois (interpréteur seul, puis code traduit) et compare tout :

```powershell
build\windows-vs2022\bin\Release\ps5v-cli.exe x86run tests\x86\bin\benchmark-static.elf --jit-verify
```

Commandes graphiques (détails, validation et mesures : [docs/gpu-commands.md](docs/gpu-commands.md)) : le
programme `gpu` dessine dans des surfaces ; `--gpu compare` les fait exécuter aussi par Vulkan et compare
les images pixel à pixel, `--gpu-dump` les enregistre en PNG :

```powershell
build\windows-vs2022\bin\Release\ps5v-cli.exe x86run tests\x86\bin\gpu-static.elf --gpu compare --gpu-dump images
```

Shaders de pixels (détails : [docs/gpu-shaders.md](docs/gpu-shaders.md)) : le programme `shaders` charge
des programmes PVS, dessine avec des textures et présente 48 images ; `--gpu-frames` enregistre chaque image
présentée. Dans l'interface, la page *Analyse x86-64* les montre en direct (vue « Écran », 60 images/s) :

```powershell
build\windows-vs2022\bin\Release\ps5v-cli.exe x86run tests\x86\bin\shaders-static.elf --gpu compare --gpu-frames images
```

Shaders RDNA 2 (détails : [docs/gpu-rdna.md](docs/gpu-rdna.md)) : le programme `rdna` charge le code machine
gfx1030 de 7 shaders écrits pour le projet en LLVM IR et compilés par le backend AMDGPU libre de LLVM
(références régénérées par `scripts/rdna-references.py`), et des shaders PVS avec branches et boucles :

```powershell
build\windows-vs2022\bin\Release\ps5v-cli.exe x86run tests\x86\bin\rdna-static.elf --gpu compare --gpu-frames images
```

Shaders de calcul RDNA 2 (v0.11, [docs/gpu-rdna.md](docs/gpu-rdna.md) §9) : le programme `compute` lance 6
shaders de calcul écrits pour le projet (réduction, somme préfixe, transposition, histogramme, opérations de
vague, équation de la chaleur) sur des surfaces vues comme des tampons :

```powershell
build\windows-vs2022\bin\Release\ps5v-cli.exe x86run tests\x86\bin\compute-static.elf --gpu compare
```

Pipeline graphique RDNA 2 (v0.12, [docs/gpu-rdna.md](docs/gpu-rdna.md) §10) : le programme `graphics` dessine
avec 2 shaders de sommets (lecture d'un tampon, matrice de perspective) et 4 shaders de pixels qui interpolent
leurs paramètres ; en mode `compare`, chaque rendu est comparé pixel à pixel :

```powershell
build\windows-vs2022\bin\Release\ps5v-cli.exe x86run tests\x86\bin\graphics-static.elf --gpu compare
```

Scènes 3D (v0.13, [docs/gpu-rdna.md](docs/gpu-rdna.md) §11) : le programme `scene3d` dessine 3 images d'une
scène (triangles libres, grille indexée, triangles transparents) qui traverse les plans proche et lointain ;
en mode `compare`, la couleur et la profondeur sont comparées et les triangles découpés comptés :

```powershell
build\windows-vs2022\bin\Release\ps5v-cli.exe x86run tests\x86\bin\scene3d-static.elf --gpu compare
```

Cibles multiples (v0.14, [docs/gpu-rdna.md](docs/gpu-rdna.md) §12) : le programme `gbuffer` dessine des
parallélépipèdes dans un G-buffer (3 cibles et profondeur écrite par le shader), dans 8 cibles, puis dans une
cible sans profondeur avec élimination des faces ; en mode `compare`, chaque cible et la profondeur sont
comparées, et les primitives comptées par les deux rendus :

```powershell
build\windows-vs2022\bin\Release\ps5v-cli.exe x86run tests\x86\bin\gbuffer-static.elf --gpu compare
```

Échantillonnage des textures (v0.15, [docs/gpu-rdna.md](docs/gpu-rdna.md) §13) : le programme `sampling`
dessine un carré texturé dans les 18 états de l'échantillonneur (2 filtres × 9 adressages) sur 5 jeux de
coordonnées, puis des triangles en perspective qui lisent deux textures avec deux échantillonneurs ; en mode
`compare`, l'écart avec l'échantillonneur de Vulkan est mesuré :

```powershell
build\windows-vs2022\bin\Release\ps5v-cli.exe x86run tests\x86\bin\sampling-static.elf --gpu compare
```

Mipmaps (v0.16, [docs/gpu-rdna.md](docs/gpu-rdna.md) §15) : le programme `mipmaps` dessine deux textures à
plusieurs niveaux (6 et 5 niveaux empilés dans une surface) à 4 niveaux de détail constants dans 8 états,
puis des triangles en perspective au niveau de détail implicite (calculé sur les quads 2 × 2), avec biais
(`image_sample_b`) et LOD donné (`image_sample_l`), et vérifie 3 refus ; en mode `compare`, l'écart de couleur
avec Vulkan est mesuré dessin par dessin :

```powershell
build\windows-vs2022\bin\Release\ps5v-cli.exe x86run tests\x86\bin\mipmaps-static.elf --gpu compare
```

Dérivées (v0.17, [docs/gpu-rdna.md](docs/gpu-rdna.md) §16) : le programme `derivatives` dessine sur 4 cibles
les dérivées fines et grossières écrites par LLVM (`DPP quad_perm` en mode quad entier), d'un carré puis de
triangles en perspective ; il échange des valeurs en mode exact (`ds_swizzle_b32`, DPP avec et sans
`bound_ctrl`), échantillonne avec des dérivées données (`image_sample_d`) et vérifie 3 refus. En mode
`compare`, Vulkan (opérations de quad de Vulkan 1.1) donne les mêmes images que la référence pour le carré et
les échanges en mode exact :

```powershell
build\windows-vs2022\bin\Release\ps5v-cli.exe x86run tests\x86\bin\derivatives-static.elf --gpu compare
```

Programmes multi-threads sur plusieurs cœurs (détails et mesures : [docs/x86-system.md](docs/x86-system.md)) :

```powershell
build\windows-vs2022\bin\Release\ps5v-cli.exe x86run tests\x86\bin\threads-pie.elf --cores 4
build\windows-vs2022\bin\Release\ps5v-cli.exe x86run tests\x86\bin\parallel-static.elf --cores 4 --quiet
```

Exploitation du matériel (détails : [docs/hardware.md](docs/hardware.md)) :

```powershell
build\windows-vs2022\bin\Release\ps5v-cli.exe bench --cores 4        # accélération mesurée 1 cœur -> 4 cœurs
build\windows-vs2022\bin\Release\ps5v-cli.exe run tests\homebrew\smp_parallel_sum.pvxasm --cores 4
```

Au premier lancement, `PS5Virtual.exe` mesure votre processeur et choisit les cœurs, l'horloge, la mémoire
et le GPU (page **Matériel** pour voir l'utilisation en direct et refaire la mesure).

Dans l'interface : *Tableau de bord → Lancer la démo graphique* (dégradé animé + carré déplaçable avec
la croix directionnelle, le stick gauche ou les flèches du clavier).

Options de `PS5Virtual.exe` pour l'automatisation : `--run <programme>`, `--page <nom>`,
`--backend auto|vulkan|software`, `--screenshot <png>`, `--frame-screenshot <png>`, `--quit-after <ms>`,
`--config <ini>`, `--analyze <elf>` (avec `--analyze-run` pour l'exécuter dans l'interpréteur).

Configuration : `%LOCALAPPDATA%\PS5Virtual\ps5virtual.ini` (modifiable dans *Configuration…*).
Journal : `%LOCALAPPDATA%\PS5Virtual\logs\ps5virtual.log`.

## VS Code

1. Installer les extensions recommandées (`.vscode/extensions.json`) : C/C++, CMake Tools, PowerShell.
2. Définir la variable d'environnement `QT_ROOT_DIR`, puis ouvrir le dossier dans VS Code.
3. CMake Tools lit `CMakePresets.json` : choisir le preset `windows-ninja` (environnement MSVC configuré
   automatiquement) ou `windows-vs2022`, puis *Build* (F7).
4. Débogage : configurations « PS5Virtual (Windows, MSVC) » et « ps5v-cli run hello » (`.vscode/launch.json`).
5. Tâches (`Ctrl+Shift+B`) : analyse de l'environnement, compilation + tests.

## Linux (développement et CI)

```bash
sudo apt install ninja-build qt6-base-dev libvulkan-dev mesa-vulkan-drivers xvfb libgl-dev libxkbcommon-dev
cmake --preset linux-release && cmake --build --preset linux-release && ctest --preset linux-release
```

Compilation croisée vers Windows (cœur, CLI et tests, sans Qt) pour vérifier le code Win32 depuis Linux :

```bash
cmake -S . -B build-mingw -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/mingw-w64-x86_64.cmake -DPS5V_BUILD_GUI=OFF
cmake --build build-mingw
```

## Structure

```
src/core            journalisation, configuration, Result<T>
src/emulator        machine expérimentale : memory/ cpu/ interrupts/ scheduler/ system/ diagnostics/
src/graphics        sonde Vulkan, statistiques de trames ; qt/ vues de rendu Vulkan et logicielle ; shaders/
src/input           manettes (SDL3)
src/storage         bibliothèque de programmes
src/loader          chargeur ELF64 x86-64 (non chiffré)
src/x86             désassembleur (Zydis), interpréteur x86-64, couche système (threads, mémoire, TLS), exécution native
src/host            topologie CPU, réglage des threads, mémoire hôte, profil matériel
src/compatibility   inventaire des fonctionnalités, identification de fichiers
src/frontend        interface Qt 6 (pages, fenêtre de configuration)
src/app             points d'entrée PS5Virtual (GUI) et ps5v-cli
tests/unit|integration|homebrew   GoogleTest + programmes de test écrits pour le projet
tests/x86           programmes x86-64 de test (sources C, binaires, listings llvm-objdump de référence)
tests/unit/X86DiffCases.inc   instructions du test différentiel (générées par scripts/gen-x86-diff-cases.py)
docs/               architecture, feuille de route, limites, ISA PVX-1, informations publiques PS5
scripts/            analyse d'environnement, compilation Windows, shaders, programmes x86-64 de test
```

## Documentation

- [docs/architecture.md](docs/architecture.md) — architecture, choix techniques, difficultés
- [docs/hardware.md](docs/hardware.md) — exploitation du processeur, de la mémoire et du GPU, mesures
- [docs/elf-x86.md](docs/elf-x86.md) — chargeur ELF64, désassembleur x86-64, programmes de test, mémoire 64 bits
- [docs/x86-interpreter.md](docs/x86-interpreter.md) — interpréteur x86-64, test différentiel, exécution native, mesures
- [docs/x86-system.md](docs/x86-system.md) — couche système, threads multi-cœurs, atomiques, mesures d'accélération
- [docs/x86-performance.md](docs/x86-performance.md) — profils, synchronisation, recompilation dynamique : mesures et décision
- [docs/gpu-commands.md](docs/gpu-commands.md) — processeur de commandes graphiques : format, règles, Vulkan, comparaisons, mesures
- [docs/gpu-shaders.md](docs/gpu-shaders.md) — shaders de pixels : jeu d'instructions PVS, branches et boucles, traduction SPIR-V, textures, affichage, écarts mesurés
- [docs/gpu-rdna.md](docs/gpu-rdna.md) — sous-ensemble de l'ISA RDNA 2 (gfx1030) : décodage, interprète par vagues, traduction SPIR-V, shaders de calcul (v0.11), pipeline graphique (v0.12), scènes 3D (v0.13), faces, bande de garde et cibles multiples (v0.14), rendu par tuiles et échantillonnage (v0.15), quads, mipmaps et interprète pré-décodé (v0.16), rastérisation plus rapide, échanges dans les quads et `image_sample_d` (v0.17), validation
- [docs/roadmap.md](docs/roadmap.md) — étapes, critères de validation, prochaine étape
- [docs/limitations.md](docs/limitations.md) — limites actuelles et blocages
- [docs/pvx1-isa.md](docs/pvx1-isa.md) — spécification du processeur pédagogique et de la machine
- [docs/ps5-hardware-public-info.md](docs/ps5-hardware-public-info.md) — connu / hypothèses / inconnu
- [docs/dependencies.md](docs/dependencies.md) — dépendances et versions
- [CHANGELOG.md](CHANGELOG.md), [LICENSES.md](LICENSES.md)

## Cadre légal

Le projet n'inclut ni ne télécharge aucun jeu, firmware, clé cryptographique ou ressource propriétaire ;
il ne contourne aucun DRM, chiffrement ou mécanisme d'authentification et ne se connecte à aucun service
Sony. Les tests utilisent uniquement des programmes écrits pour le projet.
« PlayStation » et « PS5 » sont des marques de Sony Interactive Entertainment ; ce projet n'est ni affilié
à Sony ni approuvé par Sony.
