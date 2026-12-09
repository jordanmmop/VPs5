# Feuille de route

Chaque étape n'est considérée comme terminée que lorsque ses critères sont vérifiés par des tests exécutés.

## Étape 0.1 — infrastructure et machine expérimentale (faite)

| Objectif | Statut | Vérification |
|---|---|---|
| Noyau d'application, configuration, journalisation | fait | `LoggerTest`, `ConfigTest` |
| Mémoire virtuelle avec contrôle des limites et permissions | fait | `GuestMemoryTest` (10 tests) |
| Processeur pédagogique PVX-1 + assembleur | fait | `CpuTest`, `AssemblerTest`, 7 programmes homebrew |
| Ordonnanceur d'événements, interruptions | fait | `SchedulerTest`, `InterruptControllerTest`, `timer_irq` |
| Exécution cadencée, pas à pas | fait | `ExecutionControllerTest` |
| Interface (9 pages, configuration), rendu Vulkan + logiciel | fait | captures automatisées (`--screenshot`) sous Xvfb/llvmpipe |
| Manettes SDL3 | expérimental | initialisation testée ; manettes réelles non testées |
| Compilation Windows MSVC | **non vérifiée** | workflow CI prêt (`.github/workflows/ci.yml`) mais les runs GitHub Actions échouent au démarrage (réglage du dépôt) ; voir limitations |

## Étape 0.2 — exploitation du matériel du PC (faite)

Multi-cœurs invité exécuté sur plusieurs threads hôte, réglage des threads, RAM invitée gérée par le
système, choix du GPU, profil matériel automatique. Détails et mesures : [hardware.md](hardware.md).
Ce travail prépare l'émulation des 8 cœurs / 16 threads de la PS5 (étapes suivantes).

## Étape 0.3 — chargeur ELF64 et décodeur x86-64, analyse statique (faite)

| Objectif | Statut | Vérification |
|---|---|---|
| Programmes x86-64 de test (Clang/LLD, statiques et PIE) | fait | 8 binaires reproductibles à l'octet près, sources et script versionnés |
| Chargeur ELF64 avec refus explicite des fichiers chiffrés ou non pris en charge | fait | `ElfLoaderTest` (8 tests), `FileProbeTest`, tests CLI |
| Décodeur x86-64 (Zydis 4.1.1) comparé à `llvm-objdump` | fait | 1 870 instructions : adresses et longueurs identiques, texte identique après normalisation documentée |
| Mémoire invitée 64 bits (47 bits) | fait | `GuestMemoryTest` (cas au-delà de 4 Gio) |

Détails : [elf-x86.md](elf-x86.md). Aucune instruction x86-64 n'est encore exécutée.

## Étape 0.4 — interpréteur x86-64 d'un sous-ensemble, exécution native comparée (faite)

| Objectif | Statut | Vérification |
|---|---|---|
| Les 8 programmes de test affichent exactement leur sortie attendue | fait | `X86ProgramTest` (+ `benchmark`) |
| Instruction non prise en charge → erreur explicite, jamais d'approximation | fait | `X86InterpreterTest.Unsupported*` |
| AVX / AVX2 / FMA | fait | test différentiel (333 formes, 6,66 M exécutions en campagne longue) |
| Comparaison mesurée avec l'exécution native | fait | `ps5v-cli x86run --compare` : 53 à 76 fois plus lent que le natif |

Détails : [x86-interpreter.md](x86-interpreter.md).

## Étape 0.5 — couche système minimale et threads multi-cœurs (faite)

| Objectif | Statut | Vérification |
|---|---|---|
| Mémoire dynamique, horloge, TLS | fait | `heap`, `tls`, `syscalls` : sorties exactes ; `heap` identique en natif |
| Threads sur plusieurs cœurs, ordonnancement de la v0.2 réutilisé, atomiques | fait | `threads`, `parallel` sur 1 à 8 cœurs ; 300 exécutions parallèles ; contre-épreuve d'atomicité |
| Instructions ajoutées seulement quand du code compilé en a besoin | fait | 3 instructions vectorielles exigées par `heap.c`, chacune validée par le test différentiel |

Détails et mesures : [x86-system.md](x86-system.md). Accélération de ×2,9 sur 3 à 4 cœurs pour une charge de
calcul, ralentissement de ×2,6 pour une charge dominée par la synchronisation.

## Étape 0.6 — performances de l'exécution invitée, mesurées d'abord (faite)

| Objectif | Statut | Vérification |
|---|---|---|
| Profiler `benchmark`, `parallel` et `threads` | fait | callgrind (143 à 184 instructions hôte par instruction invitée), profil intégré `x86run --profile` |
| Synchronisation et changement de thread moins coûteux | fait | cœurs libres par défaut : `parallel` ×3,9 sur 4 cœurs ; `threads` comparé au même algorithme natif (la contention ralentit aussi le vrai processeur) ; attente active essayée puis retirée (mesure défavorable) |
| Recompilation dynamique comparée en permanence à l'interpréteur, adoptée si le gain le justifie | **adoptée** (expérimentale) | identique à l'interpréteur (programmes complets, mémoire comprise), test différentiel, contre-épreuves ; ×15 sur `benchmark`, ×46 sur `parallel` |

Détails, mesures et décision : [x86-performance.md](x86-performance.md).

## Étape 0.7 — élargir le code traduit, toujours mesuré (faite)

| Objectif | Statut | Vérification |
|---|---|---|
| Traduire le vectoriel (VEX : AVX, AVX2, FMA), la division et les retours, chaque forme validée contre le vrai processeur | fait | 385 formes sur 397 exécutées en code traduit dans le test différentiel (1,96 M exécutions en campagne longue, aucune divergence) ; fautes `#DE` laissées à l'interpréteur et testées ; table de cibles indirectes |
| Programmes de test plus longs pour mesurer ces ajouts | fait | `vector` (11 M instructions) et `calls` (18,8 M), sorties calculées indépendamment en Python ; 8 instructions ajoutées à l'interpréteur ; un défaut du code traduit trouvé et corrigé (registres 8 bits), avec test de non-régression |
| Cache de code partagé entre les cœurs, si la mesure le justifie | **mesuré, non retenu** | traduction dupliquée ≤ 1 ms de temps processeur par exécution, aucune sur les programmes à un thread ; le partage coûterait un registre hôte sur chaque accès mémoire |

Mesures : `vector` ×21, `calls` ×4,2, `benchmark` ×29 par rapport à l'interpréteur seul ; le code traduit
reste 2,3 à 7 fois plus lent que le natif. Détails : [x86-performance.md](x86-performance.md).

## Étape 0.8 — premier processeur de commandes graphiques expérimental (faite)

| Objectif | Statut | Vérification |
|---|---|---|
| Les programmes de test x86-64 écrivent des commandes (effacer, copier, dessiner des triangles) dans un tampon et le soumettent | fait | appel 16 `gpu_submit` (ABI v3), format PVG inventé ; programme `gpu` (610 triangles, deux threads qui soumettent en parallèle, refus volontaires) |
| Un processeur de commandes les exécute par Vulkan et par un rendu logiciel de référence | fait | référence exacte (centres de pixels, règle haut-gauche) ; Vulkan sans fenêtre, positions exactes au 1/16 de pixel ; refus explicite de tout paquet hors format |
| Images comparées pixel à pixel | fait | aplats : 52,8 M pixels de 400 scènes aléatoires identiques ; interpolé : écart ≤ 1 (3 554 pixels sur 52,8 M) ; sortie du programme recalculée indépendamment en Python ; contre-épreuve de la règle de remplissage |

Détails : [gpu-commands.md](gpu-commands.md). Comparaisons faites sur llvmpipe (Vulkan sur le processeur) :
les GPU réels restent à vérifier, ce que permet `--gpu compare`.

## Étape 0.9 — shaders programmables expérimentaux (faite)

| Objectif | Statut | Vérification |
|---|---|---|
| Jeu d'instructions de shader inventé pour le projet, interprété sur le processeur (référence) | fait | PVS : 32 registres, entiers et flottants, textures, DISCARD, REP déroulé ; 16 programmes mal formés refusés avec leur raison ; cas limites de chaque instruction vérifiés (valeurs calculées à la main ou avec numpy) |
| Traduit en SPIR-V pour Vulkan | fait | SPIR-V 1.0 écrit directement (SSA, `NoContraction`) ; 1 001 modules validés par `spirv-val` ; chaque instruction seule identique bit à bit sur llvmpipe |
| Textures et affichage d'une surface dans la fenêtre de l'émulateur | fait | 4 emplacements de texture (surfaces, lecture au plus proche, répétition) ; paquet PRESENT ; vue « Écran » en direct de la page Analyse x86-64 (60 images/s), `--gpu-frames` |
| Images comparées pixel à pixel : exactes pour les entiers, écart mesuré pour les flottants | fait | 1 000 programmes entiers aléatoires : **identiques** (6,1 M pixels) ; 1 000 flottants sans division, racine ni interpolation : **identiques** ; avec : 0,04 % des pixels différents, causes établies (dénormaux ramenés à 0 par llvmpipe, interpolation ≤ 375 ulp amplifiée par les comparaisons) ; programme x86-64 `shaders` recalculé indépendamment en Python |

Détails : [gpu-shaders.md](gpu-shaders.md). Débit sur llvmpipe : 118 M pixels/s pour un programme de
286 instructions contre 1,6 M pixels/s pour l'interprète de référence.

## Étape 0.10 — flot de contrôle et première ISA publique réelle (faite)

| Objectif | Statut | Vérification |
|---|---|---|
| Branches et boucles dans les shaders du projet, traduites en flot de contrôle SPIR-V | fait | IF / ELSE / LOOP / BREAK structurés, pire cas borné ; `OpSelectionMerge` / `OpLoopMerge` ; programmes aléatoires avec branches identiques à Vulkan ; une erreur de dominance trouvée et corrigée |
| Sous-ensemble de l'ISA RDNA 2 publiée par AMD (gfx1030), sur des shaders écrits pour le projet et compilés par le backend AMDGPU libre de LLVM | fait | 257 instructions ; 7 shaders en LLVM IR (boucles divergentes, textures, FMA, racine corrigée) ; ce ne sont pas des shaders PS5 |
| Décodage comparé à `llvm-objdump` | fait | 3 387 instructions aux opérandes variés + 249 des shaders : texte identique ; 15 encodages hors sous-ensemble refusés |
| Interprétation (registres scalaires et vectoriels, masque EXEC) et traduction en SPIR-V | fait | interprète par vagues de 32 voies identique au modèle de la source des 7 shaders ; vagues de 1, 7 et 32 voies identiques ; Vulkan identique à l'interprète (shaders compilés et programmes aléatoires du sous-ensemble) ; conversion UNORM et FMA rendues exactes, signe des zéros mesuré |

Détails : [gpu-rdna.md](gpu-rdna.md), [gpu-shaders.md](gpu-shaders.md). Sémantique RDNA 2 non vérifiée sur
un vrai GPU ; comparaisons sur llvmpipe.

## Étape 0.11 — calcul et mémoire sur le sous-ensemble RDNA 2 (faite)

| Objectif | Statut | Vérification |
|---|---|---|
| Shaders de calcul (groupes de vagues) en LLVM IR, avec tampons (chargements scalaires et vectoriels, écritures, atomiques), LDS et barrières | fait | 6 shaders écrits pour le projet (réduction, somme préfixe, transposition, histogramme, opérations de vague, équation de la chaleur) ; interprète identique aux modèles de leurs sources ; barrières vérifiées (les retirer fausse le résultat) |
| Opérations entre voies (`v_readlane`, DPP, `v_mbcnt`, ballot, `v_permlane`, `ds_bpermute`, `ds_swizzle`) | fait, avec une limite | vague complète dans l'interprète ; dans la traduction, votes et échanges en mémoire partagée pour un groupe d'une vague ; groupes de plusieurs vagues refusés : llvmpipe n'a pas de sous-groupes de 32, donc la voie « sous-groupes » n'est pas écrite faute de pouvoir la vérifier |
| Décodage identique à `llvm-objdump` | fait | 4 586 instructions du sous-ensemble étendu + 462 des 13 shaders ; 24 encodages refusés |
| Tampons comparés entre l'interprète et Vulkan et recalculés à partir des sources ; refus testés ; débit mesuré | fait | 87 396 mots identiques (6 shaders) ; programmes aléatoires en vagues identiques ; programme x86 `compute` identique au calcul Python (222 096 mots en mode `compare`) ; 1,1 à 7 M fils/s pour l'interprète, 12 à 49 M fils/s pour Vulkan (llvmpipe) |

Détails : [gpu-rdna.md](gpu-rdna.md) §9. Sémantique non vérifiée sur un vrai GPU RDNA 2.

## Étape 0.12 — pipeline graphique RDNA 2 (faite)

| Objectif | Statut | Vérification |
|---|---|---|
| Shaders de sommets (`amdgpu_vs`) qui lisent leurs sommets dans des tampons et exportent position et paramètres (`exp pos0`, `exp param*`) | fait | 2 shaders écrits pour le projet (sommets bruts, matrice de perspective lue par `s_buffer_load_dwordx16`) ; exports identiques aux modèles de leurs sources |
| Interpolation (`v_interp_p1/p2/mov_f32`, M0) et export de couleur (`exp mrt0`) à la place de la convention de sortie du projet | fait | 4 shaders de pixels (couleur, texture × couleur, damier en interpolation linéaire avec la position, bits de l'interpolation) ; registres d'entrée selon `SPI_PS_INPUT_ADDR` ; rendu de référence identique aux modèles des sources |
| Décodage identique à `llvm-objdump` ; refus testés | fait | 4 778 instructions du sous-ensemble + 584 des 19 shaders ; 29 encodages refusés ; 4 refus de paquets dans le programme `graphics` |
| Images comparées pixel à pixel avec Vulkan et recalculées depuis les sources ; écart d'interpolation mesuré | fait | couverture identique partout ; couleurs identiques à w = 1, ±1 en perspective ; 1,46 ulp en moyenne à w = 1 (13 au plus), 2,17 en perspective sur la grille ; programme x86 `graphics` identique au calcul Python ; contre-épreuves dans l'interprète et dans la traduction |

Détails : [gpu-rdna.md](gpu-rdna.md) §10. Interpolation et arrondis choisis par le projet, non vérifiés sur un
vrai GPU RDNA 2 ; pas de découpage.

## Étape 0.13 — scènes 3D sur le pipeline RDNA 2 (faite)

| Objectif | Statut | Vérification |
|---|---|---|
| Découpage contre les plans proche et lointain au lieu du rejet ; dessin indexé (indices 16 / 32 bits, décalage) | fait | paquet `DRAW_RDNA_3D` (`0x10`) ; Sutherland–Hodgman, point d'une arête calculé depuis son sommet intérieur (arêtes partagées coupées au même point, au bit près) ; dessin indexé identique à la liste développée ; 17 refus testés |
| Tampon de profondeur (test, écriture, 8 comparaisons) et mélange avec l'alpha exporté | fait | référence identique à un modèle C++ des règles (424 triangles, 117 fragments cachés, 617 pixels mélangés) ; mélange vérifié sur les 2²⁴ triplets ; Vulkan : image `D32_SFLOAT`, mélange `SRC_ALPHA` / `ONE_MINUS_SRC_ALPHA` |
| Images comparées à Vulkan et recalculées en Python ; écart de profondeur mesuré ; triangles découpés comptés | fait | programme x86 `scene3d` identique au calcul Python (couleur, profondeur, 304 triangles : 175 entiers, 76 découpés en 118, 53 rejetés) ; couleur à ±1 contre Vulkan ; profondeur : 547 ulp en moyenne contre la référence, **1,57 ulp** contre les positions non accrochées (l'origine de l'écart) ; statistiques de découpage de Vulkan identiques triangle par triangle dans le cône de vue ; 5 contre-épreuves détectées |

Détails : [gpu-rdna.md](gpu-rdna.md) §11. x et y non découpés par la référence ; profondeur interpolée sur les
positions accrochées (choix du projet) ; rien n'est vérifié sur un vrai GPU RDNA 2.

## Étape 0.14 — faces, bande de garde et cibles multiples (faite)

| Objectif | Statut | Vérification |
|---|---|---|
| Élimination des faces (avant, arrière, sens horaire) et découpage en x et y au-delà d'une marge, pour que les comptes de primitives égalent ceux de Vulkan partout | fait | rejet contre les six plans du volume de vue ; découpage contre la bande de garde (±2w) sans profondeur et avec une seule cible, contre les plans de la vue sinon (règle de llvmpipe, lue dans Mesa) ; orientation sur les coordonnées de fenêtre en float ; primitives en sortie du découpage égales à celles de Vulkan : **466 dessins sur 466**, **495 sur 495** avec élimination (1 998 triangles autour du volume de vue) ; `scene3d` : 298 = 137 + 161 |
| Plusieurs cibles de couleur (`exp mrt1`–`mrt7`) et profondeur exportée par le shader (`exp mrtz`) | fait | paquet `DRAW_RDNA_MRT` (`0x11`, 8 cibles) ; test de profondeur après le shader, NaN → 0, bornée à [0, 1] ; 2 shaders écrits pour le projet (`gfx_ps_gbuffer`, `gfx_ps_mrt8`) ; référence identique au modèle C++ (294 912 pixels) ; Vulkan à ±2, profondeur à 0,0051 au plus ; 11 refus testés |
| Images et profondeurs comparées à Vulkan et recalculées en Python ; refus testés ; débit du rendu de référence mesuré | fait | programme x86 `gbuffer` identique au calcul Python (toutes les cibles, profondeur, 720 triangles dont 298 éliminés) ; 8 contre-épreuves détectées ; débit : 3,6 à 7,4 M pixels/s à 1280 × 720 sur un thread, 71 % du temps dans l'interprétation des shaders de pixels (callgrind) ; llvmpipe 11 à 24 fois plus rapide |

Détails : [gpu-rdna.md](gpu-rdna.md) §12. Bande de garde prise à llvmpipe pour comparer, pas au matériel ;
traitement du NaN de `mrtz` choisi par le projet ; rien n'est vérifié sur un vrai GPU RDNA 2.

## Étape 0.15 — rendu de référence par tuiles et échantillonnage des textures (faite)

| Objectif | Statut | Vérification |
|---|---|---|
| Rendu de référence parallèle par tuiles d'écran, images identiques au bit près à celles d'un seul thread ; vagues mieux remplies | fait | première passe (sommets, découpage, faces) sur un thread, tuiles dessinées par plusieurs threads hôtes dans l'ordre du dessin, vagues regroupant plusieurs sous-triangles tant qu'aucun pixel ne revient ; **100 images identiques** (10 dessins × 10 réglages : 1 à 8 threads, tuiles de 8 à 1024, vagues de 7 ou 32 voies) : cibles, profondeur, compteurs, fragments ; erreur de vague signalée pour tout réglage |
| Accélération mesurée de 1 à 4 threads, débit avant et après | fait | meilleur dessin, 3 passes alternées avec le binaire de la v0.14 (4 threads matériels) : de 1 à 4 threads **×3,38 à ×3,98** en 1280 × 720, ×1,00 à ×1,03 en 64 × 48 (une seule tuile) ; v0.15 sur 4 threads **×3,72 à ×4,60** plus rapide que la v0.14 en 1280 × 720, ×1,02 à ×1,12 en 64 × 48 ; un premier écart (v0.15 jusqu'à 1,47 × plus lente en 64 × 48) trouvé et corrigé (tableaux gardés d'un dessin à l'autre) |
| Échantillonnage des textures (`image_sample`, `_l`, `_lz` : au plus proche, bilinéaire ; répétition, bord, miroir), écart avec l'échantillonneur de Vulkan mesuré ; textures recalculées en Python ; refus testés | fait | définition du projet appliquée par la référence et la traduction ; référence identique à un modèle C++ (198 images) et au calcul Python du programme `sampling` ; llvmpipe : au plus proche identique sauf en miroir exactement sur les bords des texels (7 722 pixels sur 15 360 : llvmpipe réfléchit la coordonnée), bilinéaire à ±1 (19 338 sur 110 592) ; 14 refus au chargement et 5 refus de paquets testés ; 21 contre-épreuves détectées |

Détails : [gpu-rdna.md](gpu-rdna.md) §13. Un seul niveau de texture ; échantillonneur fixé par le dessin ;
accélération seulement sur les grandes cibles ; rien n'est vérifié sur un vrai GPU RDNA 2.

## Étape 0.16 — quads, dérivées et mipmaps ; interprète des shaders plus rapide (faite)

| Objectif | Statut | Vérification |
|---|---|---|
| Interprète pré-décodé : instructions vectorielles fréquentes décodées au chargement, opérandes résolus, exécutées pour 32 voies à la fois ; images inchangées au bit près ; gain mesuré sur les dessins de §12.7 et §13.7 | fait | **36 dessins identiques** au chemin générique (9 dessins × 2 tailles × 1 et 4 threads, 9 828 864 pixels, toutes les cibles et la profondeur) ; programmes aléatoires et interpolation aléatoire identiques (sauf la charge utile des NaN, qui dépend du compilateur dans les deux chemins) ; 11 contre-épreuves détectées ; gain (meilleur de 3 passes, même binaire) : **×1,19 à ×1,44** sur un thread en 64 × 48, **×1,23 à ×1,72** en 1280 × 720 (×1,20 à ×1,46 et ×1,18 à ×1,66 sur 4 threads) ; callgrind : −43 % d'instructions dans les vagues de pixels d'un dessin couleur-profondeur 1280 × 720 |
| Vagues formées de quads 2 × 2 dans la référence, voies auxiliaires (inactives jusqu'à `s_wqm_b32`, exports ignorés) | fait | mêmes pixels et mêmes poids que la rastérisation par pixel ; images des tests antérieurs inchangées ; voies auxiliaires comptées : 30 à 47 % des voies en 64 × 48, 2,6 à 6,5 % en 1280 × 720 ; temps contre le binaire d'avant les quads : ×1,14 à ×1,41 en 64 × 48 (petits triangles), ×0,83 à ×1,04 en 1280 × 720 grâce à la rastérisation par pas entiers (la première version des quads coûtait +15 % d'instructions) |
| Niveau de détail implicite d'`image_sample`, textures à plusieurs niveaux (empilés dans une surface), filtrage au niveau le plus proche ou linéaire entre niveaux, `image_sample_b` ; écart de niveau et de couleur mesuré contre llvmpipe ; mipmaps recalculées en Python ; refus testés | fait | référence identique à un modèle C++ (72 images) et au calcul Python du programme `mipmaps` ; seuils du niveau le plus proche vérifiés sans modèle ; llvmpipe : niveau le plus proche identique sauf aux seuils exacts k + 0,5 (1 120 pixels sur 2 758 656), position entre niveaux à 0,047 de λ au plus (log2 approché supposé), aux seuils exacts, llvmpipe prend le niveau le plus grossier à 1,5, 3,5 et 5,5 ; couleurs à 11 au plus sur `gfx_ps_sample`, 12 sur `gfx_ps_mip`, 1 au plus avec un LOD donné ; 3 refus de paquets ; 9 contre-épreuves C++ et 5 Python détectées (le programme `mipmaps` a reçu un carré aux seuils exacts après une contre-épreuve Python manquée) |

Détails : [gpu-rdna.md](gpu-rdna.md) §14 et §15. Dérivées seulement pour le niveau de détail (`DPP quad_perm` dans
les shaders de pixels reporté) ; convention de chaîne du projet ; rien n'est vérifié sur un vrai GPU RDNA 2.

## Étape 0.17 — rastérisation plus rapide ; échanges dans les quads et dérivées données (faite)

| Objectif | Statut | Vérification |
|---|---|---|
| Rastérisation plus rapide, images identiques au bit près, gain mesuré | fait, sauf le calcul des poids de proche en proche | rangées de quads bornées en entiers, **vagues compactes** sans voies auxiliaires pour les shaders qui ne voient pas leurs quads, écriture et conversion sans branchement ni bibliothèque C, **première passe sur plusieurs threads** ; poids et perspective toujours calculés pixel par pixel : chaque poids est un quotient arrondi, un pas incrémental changerait les bits ; **144 images du banc identiques** à celles de la v0.16, 168 rendus par tuiles identiques à un thread ; gain (meilleur de 3 passes alternées contre le binaire de la v0.16) : ×1,23 à ×1,93 par dessin sur un thread en 64 × 48, ×1,27 à ×1,76 en 1280 × 720 ; sur 4 threads ×1,53 à ×2,20 et ×1,21 à ×1,63 ; texture à 5 niveaux (voies auxiliaires gardées) ×1,13 à ×1,61 ; callgrind : reste du dessin −34 à −35 %, l'interprète passe à 56–64 % des instructions |
| `DPP quad_perm` et `ds_swizzle_b32` en mode quad dans les shaders de pixels, traduits par les opérations de quad de SPIR-V | fait | référence identique à un modèle C++ (76 668 pixels de dérivées, 93 034 en mode exact) et au calcul Python du programme `derivatives` ; Vulkan 1.1 sur llvmpipe : dérivées fines de f et mode exact **identiques au bit près** (24 768 et 9 368 pixels), dérivées de u interpolé à 39 × 2⁻²⁴ près sur de grands triangles, jusqu'à 0,013 sur de petits (interpolation) ; 11 refus au chargement et le refus de Vulkan sans opérations de quad testés |
| `image_sample_d` ; `image_sample_c` si le temps le permet | `image_sample_d` fait ; `image_sample_c` reporté | λ des dérivées données identique au modèle (672 120 pixels) et au calcul Python ; écart avec llvmpipe : 1 au plus au niveau le plus proche, 2 en linéaire entre niveaux ; `image_sample_c` reste refusé au décodage |
| Contre-épreuves, débit des échanges | fait | C++ : 14 sur 15 détectées, la quinzième équivalente (dx et dy échangés : λ symétrique) ; Python : 7 sur 7 ; un défaut de `Grad` d'abord invisible a fait borner l'écart d'`image_sample_d` avec Vulkan ; débit : `gfx_ps_deriv` 44,0 ms, `gfx_ps_swizzle` 15,2 ms, `gfx_ps_grad` 39,0 ms (`gfx_ps_mip` 27,3 ms) pour environ 173 000 fragments en 64 × 48 ; llvmpipe ×4,5 à ×4,7 plus rapide |

Détails : [gpu-rdna.md](gpu-rdna.md) §16. Échanges limités au quad, sans branchement dans le même shader ; rien
n'est vérifié sur un vrai GPU RDNA 2.

## Étape 0.18 — prochaine étape proposée : comparaison de profondeur et ombres ; interprète plus rapide

Toujours sur des shaders écrits pour le projet et compilés par LLVM, sans donnée de la PS5 :

1. **Comparaison de profondeur et ombres** :
   - `image_sample_c` et `image_sample_c_lz` (puis `_c_l` si le temps le permet) ;
   - une texture de profondeur (D32 côté Vulkan, surface de floats côté référence) et un opérateur de
     comparaison dans l'échantillonneur ;
   - une comparaison filtrée définie par le projet : chacun des 4 texels comparé, puis le filtre bilinéaire.
     Elle sera mesurée contre llvmpipe ;
   - un programme x86-64 en deux passes (carte d'ombre rendue en profondeur, puis scène qui la compare),
     recalculé en Python.
2. **Interprète plus rapide** : il pèse maintenant 56 à 64 % des instructions d'un dessin en 1280 × 720
   (callgrind, §16.3).
   - Les FMA des shaders passent par la bibliothèque C, soit environ 10 % d'un dessin. Une FMA matérielle en
     ligne, choisie à l'exécution quand le CPU l'offre, donne les mêmes bits : une FMA est arrondie une seule
     fois dans les deux cas.
   - Les autres pistes seront mesurées d'abord.
3. *Critères* :
   - comparaison de profondeur identique à un modèle et recalculée en Python ;
   - écart avec llvmpipe mesuré et borné ;
   - refus testés ;
   - images identiques au bit près avant et après l'accélération, et gain mesuré.

## Étapes suivantes (ordre indicatif)
- Code traduit : accès mémoire moins coûteux (registres de travail sans sauvegarde quand ils sont morts,
  contrôle de TLB allégé pour la pile), traduction plus rapide ; mesuré comme en 0.6 et 0.7.
- ~~Couche HLE minimale (sortie console, temps, mémoire, threads)~~ et ~~multi-thread invité,
  synchronisation, ordonnancement~~ : faits en 0.5 pour les programmes de test (jusqu'à 8 cœurs invités).
- ~~Processeur de commandes GPU expérimental~~ (0.8) et ~~shaders traduits en SPIR-V~~ (0.9, jeu
  d'instructions inventé) ; ~~recompilation de shaders RDNA 2 → SPIR-V~~ (0.10, shaders de pixels écrits
  pour le projet) ; ~~calcul et mémoire~~ (0.11) ; ~~pipeline graphique~~ (0.12) ; ~~scènes 3D (découpage, indices,
  profondeur, mélange)~~ (0.13) ; ~~faces, bande de garde, cibles multiples~~ (0.14) ; ~~rendu de référence
  parallèle et échantillonnage des textures~~ (0.15) ; ~~quads, mipmaps et interprète pré-décodé~~ (0.16) ;
  ~~rastérisation plus rapide, échanges dans les quads et dérivées données~~ (0.17) ; comparaison de profondeur
  et interprète plus rapide (proposé en 0.18).
- Audio, stockage, puis compatibilité avec des homebrew dont la distribution est autorisée.

La compatibilité avec des logiciels PS5 réels ne sera annoncée qu'avec des tests démontrant leur exécution.
