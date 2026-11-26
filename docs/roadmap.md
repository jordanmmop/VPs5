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

## Étape 0.6 — prochaine étape proposée : performances de l'exécution invitée, mesurées d'abord

L'interpréteur reste 50 à 75 fois plus lent que le processeur réel et la synchronisation multi-cœur coûte
cher. Avant tout travail sur le matériel de la PS5, réduire cet écart sur les programmes de test :

1. **Profilage** systématique (instructions hôte par instruction invitée, coût des tours et des appels
   différés) sur `benchmark`, `parallel` et `threads`.
2. **Appels système rapides** : traiter `futex_wake` sans attente et `yield` sans finir le quantum quand
   c'est sûr ; quanta adaptatifs selon la contention.
3. **Recompilation dynamique expérimentale** des blocs de base vers du code hôte, derrière une option et
   comparée en permanence à l'interpréteur par le test différentiel et les programmes de test (même sortie,
   mêmes fautes) ; adoptée seulement si le gain mesuré le justifie.
4. *Critères* : sorties identiques sur tous les programmes et toutes les configurations, gain mesuré
   publié, aucune régression des tests.

## Étapes suivantes (ordre indicatif)
- ~~Couche HLE minimale (sortie console, temps, mémoire, threads)~~ et ~~multi-thread invité,
  synchronisation, ordonnancement~~ : faits en 0.5 pour les programmes de test (jusqu'à 8 cœurs invités).
- Processeur de commandes GPU expérimental et recompilation de shaders RDNA 2 → SPIR-V sur des flux de
  commandes produits par le projet.
- Audio, stockage, puis compatibilité avec des homebrew dont la distribution est autorisée.

La compatibilité avec des logiciels PS5 réels ne sera annoncée qu'avec des tests démontrant leur exécution.
