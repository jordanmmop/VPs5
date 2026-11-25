# Feuille de route

Chaque étape n'est considérée comme terminée que lorsque ses critères sont vérifiés par des tests exécutés.

## Étape 0.1 — infrastructure et machine expérimentale (cette version)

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

## Étape 0.3 — prochaine étape proposée : chargeur ELF64 et décodeur x86-64 (analyse statique)

Pourquoi en premier : tout le code de la PS5 est du x86-64 empaqueté en ELF. Sans chargeur ni décodeur,
aucune expérience d'exécution n'est possible. Cette étape reste entièrement légale et testable.

1. **Programmes de test x86-64 du projet** : petits programmes autonomes (sans libc ni SDK) compilés avec
   Clang/LLD en ELF64 x86-64 statique, ajoutés à `tests/homebrew/x86/` avec leurs sources.
   *Test* : les binaires sont reproductibles et versionnés avec leur script de génération.
2. **Chargeur ELF64** (`src/loader/`) : en-têtes, segments `PT_LOAD`, permissions, BSS, point d'entrée,
   relocations `R_X86_64_RELATIVE` ; refus explicite (et documenté) de tout fichier chiffré ou signé.
   *Tests* : fichiers valides, tronqués, corrompus (comme `ProgramImageTest`), comparaison avec `readelf`.
3. **Décodeur x86-64** : intégration d'une bibliothèque maintenue (ex. Zydis, licence MIT) ou décodeur
   maison limité, affiché dans la page Diagnostic. *Tests* : désassemblage des programmes de test comparé
   à `llvm-objdump`.
4. **Espace d'adressage 64 bits** : étendre `GuestMemory` au-delà de 4 Gio (table à 4 niveaux) en gardant
   les mêmes garanties. *Tests* : les tests mémoire existants + nouveaux cas 64 bits.

## Étape 0.4 — premières exécutions x86-64 (prototype mesuré)

Comparer deux approches sur les programmes de test : (a) interpréteur x86-64 d'un sous-ensemble,
(b) exécution native dans un espace isolé avec interception des instructions `syscall`. Critères :
exactitude (sorties identiques à l'exécution de référence), performances mesurées, robustesse aux fautes.

## Étapes suivantes (ordre indicatif)
- Couche HLE minimale (sortie console, temps, mémoire, threads) guidée uniquement par les programmes de test.
- Multi-thread invité (8 cœurs / 16 threads), synchronisation, ordonnancement.
- Processeur de commandes GPU expérimental et recompilation de shaders RDNA 2 → SPIR-V sur des flux de
  commandes produits par le projet.
- Audio, stockage, puis compatibilité avec des homebrew dont la distribution est autorisée.

La compatibilité avec des logiciels PS5 réels ne sera annoncée qu'avec des tests démontrant leur exécution.
