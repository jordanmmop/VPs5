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

## Étape 0.3 — chargeur ELF64 et décodeur x86-64, analyse statique (faite)

| Objectif | Statut | Vérification |
|---|---|---|
| Programmes x86-64 de test (Clang/LLD, statiques et PIE) | fait | 8 binaires reproductibles à l'octet près, sources et script versionnés |
| Chargeur ELF64 avec refus explicite des fichiers chiffrés ou non pris en charge | fait | `ElfLoaderTest` (8 tests), `FileProbeTest`, tests CLI |
| Décodeur x86-64 (Zydis 4.1.1) comparé à `llvm-objdump` | fait | 1 870 instructions : adresses et longueurs identiques, texte identique après normalisation documentée |
| Mémoire invitée 64 bits (47 bits) | fait | `GuestMemoryTest` (cas au-delà de 4 Gio) |

Détails : [elf-x86.md](elf-x86.md). Aucune instruction x86-64 n'est encore exécutée.

## Étape 0.4 — prochaine étape proposée : premières exécutions x86-64 (prototype mesuré)

Objectif : exécuter les 8 programmes de `tests/x86` chargés par le chargeur ELF64 et obtenir exactement
leurs sorties attendues (texte affiché et code de sortie), avec l'ABI de test du projet.

1. **Interpréteur x86-64 d'un sous-ensemble**, construit sur le décodeur Zydis : registres généraux,
   `rflags`, instructions entières utilisées par les programmes de test (`mov`, `lea`, arithmétique,
   logique, décalages, `mul`/`mulx`/`div`, `jcc`, `call`/`ret`, `push`/`pop`), pile invitée, `syscall`
   intercepté vers l'ABI de test. Tout opcode non pris en charge produit une faute explicite (adresse,
   octets, mnémonique) au lieu d'un comportement approximatif.
2. **SSE/AVX2/FMA** pour `simd` (registres `xmm`/`ymm`), en dernier.
3. *Tests* : sortie de chaque programme comparée à la valeur attendue écrite dans sa source ; tests
   unitaires par instruction (drapeaux comparés à une exécution native sur l'hôte x86-64 quand elle est
   possible) ; mesure de la vitesse (instructions/s) comme pour PVX-1.
4. Étude comparative ensuite : exécution native isolée avec interception des `syscall` (plus rapide, mais
   plus complexe à isoler, surtout sous Windows) — décision fondée sur des mesures.

## Étapes suivantes (ordre indicatif)
- Couche HLE minimale (sortie console, temps, mémoire, threads) guidée uniquement par les programmes de test.
- Multi-thread invité (8 cœurs / 16 threads), synchronisation, ordonnancement.
- Processeur de commandes GPU expérimental et recompilation de shaders RDNA 2 → SPIR-V sur des flux de
  commandes produits par le projet.
- Audio, stockage, puis compatibilité avec des homebrew dont la distribution est autorisée.

La compatibilité avec des logiciels PS5 réels ne sera annoncée qu'avec des tests démontrant leur exécution.
