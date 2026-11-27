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

## Étape 0.8 — prochaine étape proposée : premier processeur de commandes GPU expérimental

Le processeur invité est désormais assez rapide pour produire du travail graphique. Toujours sans logiciel
PS5 et avec une convention inventée pour le projet :

1. **Tampon de commandes** écrit par les programmes de test x86-64 dans leur mémoire et soumis par un
   nouvel appel de l'ABI de test : paquets d'effacement, de copie et de dessin de triangles colorés
   (format propre au projet, inspiré seulement des principes publics des GPU : tampon circulaire, paquets,
   barrières).
2. **Processeur de commandes** qui décode ces paquets avec refus explicite de tout paquet inconnu, et les
   exécute par **Vulkan** et par un **rendu logiciel de référence**.
3. *Critères* : images Vulkan et logicielles identiques pixel à pixel (ou écarts bornés et documentés),
   captures automatisées, aucune régression ; mesures du débit de commandes.

## Étapes suivantes (ordre indicatif)
- Code traduit : accès mémoire moins coûteux (registres de travail sans sauvegarde quand ils sont morts,
  contrôle de TLB allégé pour la pile), traduction plus rapide ; mesuré comme en 0.6 et 0.7.
## Étapes suivantes (ordre indicatif)
- ~~Couche HLE minimale (sortie console, temps, mémoire, threads)~~ et ~~multi-thread invité,
  synchronisation, ordonnancement~~ : faits en 0.5 pour les programmes de test (jusqu'à 8 cœurs invités).
- Processeur de commandes GPU expérimental et recompilation de shaders RDNA 2 → SPIR-V sur des flux de
  commandes produits par le projet.
- Audio, stockage, puis compatibilité avec des homebrew dont la distribution est autorisée.

La compatibilité avec des logiciels PS5 réels ne sera annoncée qu'avec des tests démontrant leur exécution.
