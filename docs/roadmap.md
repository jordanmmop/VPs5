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

## Étape 0.10 — prochaine étape proposée : flot de contrôle et première ISA publique réelle

Toujours sans aucune donnée de la PS5, en se rapprochant d'un vrai GPU :

1. **Branches et boucles** dans les shaders du projet, traduites en flot de contrôle structuré SPIR-V
   (prérequis de tout code de GPU réel), comparées comme en 0.9.
2. **Sous-ensemble de l'ISA RDNA 2 publiée par AMD** (cible `gfx1030`) : shaders écrits pour le projet,
   compilés par le backend AMDGPU libre de LLVM, décodés (comparés à `llvm-objdump`), interprétés (registres
   scalaires et vectoriels, masque EXEC) et traduits en SPIR-V. Ce ne sont **pas** des shaders de la PS5, dont
   le GPU est une variante non documentée publiquement.
3. *Critères* : décodage identique à `llvm-objdump` ; images comparées pixel à pixel entre l'interprète
   RDNA 2, la traduction SPIR-V et le même shader en PVS ou GLSL ; refus explicite de toute instruction hors
   du sous-ensemble ; débit mesuré.

## Étapes suivantes (ordre indicatif)
- Code traduit : accès mémoire moins coûteux (registres de travail sans sauvegarde quand ils sont morts,
  contrôle de TLB allégé pour la pile), traduction plus rapide ; mesuré comme en 0.6 et 0.7.
## Étapes suivantes (ordre indicatif)
- ~~Couche HLE minimale (sortie console, temps, mémoire, threads)~~ et ~~multi-thread invité,
  synchronisation, ordonnancement~~ : faits en 0.5 pour les programmes de test (jusqu'à 8 cœurs invités).
- ~~Processeur de commandes GPU expérimental~~ (0.8) et ~~shaders traduits en SPIR-V~~ (0.9, jeu
  d'instructions inventé) ; recompilation de shaders RDNA 2 → SPIR-V sur des shaders produits par le projet
  (proposée en 0.10).
- Audio, stockage, puis compatibilité avec des homebrew dont la distribution est autorisée.

La compatibilité avec des logiciels PS5 réels ne sera annoncée qu'avec des tests démontrant leur exécution.
