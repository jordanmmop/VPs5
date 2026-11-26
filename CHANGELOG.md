# Journal des changements

Format inspiré de *Keep a Changelog*. Versions selon SemVer (0.x : API instable).

## [0.6.0] — 2026-11-26 — performances de l'exécution x86-64, mesurées d'abord

### Ajouté
- **Recompilation dynamique des blocs** (`src/x86/X86Jit`, expérimentale, active par défaut sur un hôte
  x86-64) : instructions entières et atomiques ré-encodées pour l'hôte avec l'encodeur Zydis (registres
  invités dans les registres hôtes de même numéro, RSP invité dans le contexte), TLB logicielle par cœur dans
  le code traduit (défaut → l'interpréteur exécute l'instruction), blocs chaînés par sauts directs, budget
  d'instructions décompté à chaque entrée de bloc (comptes exacts), drapeaux sauvegardés et restaurés selon
  leur vivacité, W^X par mappage double (`memfd` / section partagée) avec repli sur `mprotect`.
  Vectoriel, division, chaînes et appels système restent interprétés.
- **Cœurs libres** (nouveau mode parallèle par défaut) : synchronisation traitée immédiatement par le cœur
  appelant sous un verrou noyau ; arrêt de tous les cœurs seulement pour `map`, `unmap`, `protect` et la
  création de thread ; `futex_wake`, `futex_wait` sans attente et `yield` sans concurrent servis sans sortir
  de l'interpréteur. Le mode v0.5 reste disponible (`--lockstep`).
- `ps5v-cli x86run --no-jit` (interpréteur seul), `--jit-verify` (deux exécutions déterministes comparées :
  sortie, fin, instructions par cœur et par thread, registres, empreinte de toute la mémoire invitée),
  `--lockstep`, `--profile` (où va le temps). Case *Recompilation dynamique* dans la page Analyse x86-64.
- `GuestMemory::generation()` (TLB vidées seulement si la carte mémoire a changé), `SystemConfig::hashMemory`,
  statistiques de traduction dans `SystemRunResult`.
- Tests : test différentiel exécuté aussi à travers le code traduit, égalité code traduit / interpréteur sur
  tous les programmes, les trois modes d'ordonnancement couverts explicitement. 198 tests au total.
- [docs/x86-performance.md](docs/x86-performance.md) : profils, changements, mesures, décision.

### Modifié
- Instructions atomiques `lock add/sub/and/or/xor/inc/dec`, `xadd`, `xchg` : une seule opération atomique
  matérielle au lieu d'une boucle de comparaison-échange.
- Encodeur Zydis activé dans la compilation (`ZYDIS_FEATURE_ENCODER`).

### Mesuré (Release, Xeon 2,3 GHz, 4 threads, médianes de 5)
- `benchmark` : 0,493 s → **0,032 s (×15)** avec le code traduit ; le natif reste 4,3 fois plus rapide.
- `parallel` : 0,388 s → **0,0084 s (×46)** sur 1 cœur ; au-delà de 2 cœurs, plus d'accélération (programme
  de 5 ms, coûts fixes). Interpréteur seul : ×3,9 sur 4 cœurs en cœurs libres (×3,5 en mode v0.5).
- `threads` (contention) : sur 4 cœurs, 0,0266 s en cœurs libres, 0,0224 s en mode v0.5 ; le même
  algorithme natif est lui aussi environ 5 fois plus lent sur 4 processeurs que sur 1.
- Instructions hôte par instruction invitée : 143,5 → 8,0 (`benchmark`), 131,3 → 1,5 (`parallel`).
- Essayé puis retiré : attente active sur le verrou noyau (plus lent sur 4 cœurs).
- Contre-épreuves : saut conditionnel inversé et décompte faussé détectés par `--jit-verify` ; drapeaux non
  restaurés détectés par le test différentiel seulement.

### Non vérifié
- Exécution sous Windows (compilation croisée MinGW uniquement), dont le mappage double et le code traduit.

## [0.5.0] — 2026-11-26 — couche système minimale et threads x86-64 multi-cœurs

### Ajouté
- **Couche système x86-64** (`src/x86/X86System`), ABI de test v2 (16 appels, inventée pour le projet) :
  `map` / `unmap` / `protect`, horloge monotone, base FS, création / fin / attente de threads, futex, `yield`.
  TLS ELF (`PT_TLS`) mis en place pour chaque thread (variante II).
- **Threads sur 1 à 8 cœurs invités** : un interpréteur par cœur, mémoire partagée, quanta exécutés par
  `emu::QuantumRunner`, le moteur SMP de la v0.2 extrait de la machine PVX-1 et partagé ; mode séquentiel
  déterministe ; tourniquet quand il y a plus de threads que de cœurs ; appels « noyau » traités entre deux
  quanta ; détection et explication des interblocages ; budget d'instructions exact en multi-cœur.
- **Instructions atomiques** : préfixe `lock` (add, adc, sub, sbb, and, or, xor, inc, dec, neg, not, xadd,
  cmpxchg) et `xchg` mémoire réellement atomiques (`std::atomic_ref`), `xadd`, `cmpxchg`, `mfence`, `lfence`,
  `sfence`. Segments FS/GS.
- Instructions exigées par du code compilé : `vpunpcklqdq`, `vpcmpeqd`, `vpcmpeqq` (222 mnémoniques au total).
- `GuestMemory::unmapRam`. Exécution native : appels mémoire et horloge de l'ABI v2 (threads et TLS refusés
  explicitement).
- `ps5v-cli x86run --cores N [--sequential] [--quantum N]` ; choix des cœurs dans la page Analyse x86-64.
- Programmes de test `heap`, `tls`, `threads`, `parallel`, `syscalls`, `deadlock`, `threadfault`, en-tête
  `ps5v_system.h` (mutex à futex). 194 tests au total.

### Mesuré
- `parallel` (8 threads, 56 M instructions) : ×2,1 sur 2 cœurs, ×2,9 sur 3 et 4 cœurs (hôte à 4 threads).
- `threads` (dominé par la synchronisation) : ≈ 2,6 fois plus lent sur 4 cœurs que sur 1.
- Test différentiel en campagne longue : 7 420 000 exécutions (371 formes), aucune divergence.
- Contre-épreuve : avec des `lock` volontairement non atomiques, l'échec est détecté à chaque essai.

### Non vérifié
- Exécution sous Windows (compilation croisée MinGW uniquement), dont le chemin natif.

## [0.4.0] — 2026-11-25 — interpréteur x86-64 et exécution native comparée

### Ajouté
- **Interpréteur x86-64** (`src/x86/X86Interpreter`) construit sur le décodeur Zydis : 214 mnémoniques
  (entiers du code C compilé, BMI1/BMI2, AVX/AVX2/FMA en VEX), drapeaux exacts, registres `ymm`, blocs de
  base mis en cache (pages non inscriptibles uniquement) et chaînés, fautes précises (`#DE`, `#UD`, `#GP`
  d'alignement, fautes mémoire). Toute instruction hors du sous-ensemble arrête le programme avec un
  message explicite (adresse, octets, instruction, raison).
- **Appels système interceptés** : `syscall` transmis à l'ABI de test du projet (exit, putchar, puts).
- **Exécution native comparée** (`src/x86/NativeRunner`) : `syscall` remplacé par `ud2`, piège traité par
  l'hôte (SIGILL sur pile de signal alternative sous Linux, gestionnaire vectorisé sous Windows), pile
  dédiée, délai maximal. Sans isolation : réservée aux programmes de test.
- `ps5v-cli x86run <elf> [--max N] [--trace N] [--native] [--compare] [--timeout S]` ; boutons *Exécuter* et
  *Comparer avec l'exécution native* dans la page Analyse x86-64 ; option `--analyze-run`.
- Programmes de test `benchmark` (crible, hachage, produit scalaire), `fault`, `spin`.
- **Test différentiel** : 333 formes d'instructions exécutées par l'interpréteur et par le processeur hôte
  avec des entrées aléatoires (`scripts/gen-x86-diff-cases.py`, encodages `llvm-mc`). 179 tests au total.

### Mesuré
- Les 8 programmes de test (et `benchmark`) : sorties exactes dans l'interpréteur, identiques à l'exécution
  native. Campagne différentielle longue : 6 660 000 exécutions, aucune divergence.
- `benchmark` (59,9 M instructions) : interpréteur 116 à 135 MIPS, **53 à 76 fois plus lent** que
  l'exécution native (Release, Xeon 2,1 GHz).

### Corrigé (trouvé par les nouveaux tests)
- Décalage ou rotation 32 bits de compte nul : les 32 bits hauts du registre sont mis à zéro, comme sur le
  processeur réel.
- Exécution native en Release : retour du gestionnaire de piège refusé par la glibc renforcée.

### Non vérifié
- Exécution native sous Windows (compilée par MinGW uniquement) ; propagation des NaN à deux opérandes NaN.

## [0.3.0] — 2026-11-25 — chargeur ELF64 et décodeur x86-64 (analyse statique)

### Ajouté
- **Programmes x86-64 de test** (`tests/x86`) : 4 programmes C autonomes (`hello`, `fibonacci`,
  `relocations`, `simd` AVX2/FMA) compilés avec Clang/LLD 18 en versions statique et PIE, avec une ABI de
  test propre au projet ; génération reproductible à l'octet près (`scripts/build-x86-tests.sh`) et
  listings `llvm-objdump` de référence versionnés.
- **Chargeur ELF64** (`src/loader`) : ELF64 x86-64 `ET_EXEC` et PIE sans chargeur dynamique, segments,
  BSS, droits par page, relocations `R_X86_64_RELATIVE`, RELRO en lecture seule, PIE chargé au-dessus de
  4 Gio. Refus explicite de tout fichier chiffré, signé ou non pris en charge (32 bits, autre architecture,
  liaison dynamique, autres relocations…) ; lecture bornée des fichiers non fiables.
- **Désassembleur x86-64** (`src/x86`) avec **Zydis 4.1.1** (MIT) : syntaxe Intel alignée sur
  `llvm-objdump`, cibles de branchement à l'adresse invitée, octets invalides signalés.
- **Mémoire invitée 64 bits** : espace de 47 bits, table radix à quatre niveaux au-delà de 4 Gio
  (chemin rapide inchangé en dessous).
- `ps5v-cli elf <fichier> [--load] [--base ADR]`, `ps5v-cli x86dis <fichier> [--base ADR] [--max N]` ;
  `ps5v-cli probe` valide désormais les ELF avec le chargeur.
- Page **Analyse x86-64** dans l'interface (résumé, carte mémoire effective, listing) et option
  `PS5Virtual --analyze <fichier>` ; programmes de test copiés dans `<exe>/x86-tests`.
- Inventaire des fonctionnalités : zone « x86-64 (analyse) » ; la zone « PS5 » reste entièrement « absent ».
- 161 tests (20 nouveaux), dont la comparaison des 1 870 instructions des programmes de test avec
  `llvm-objdump` : adresses et longueurs identiques ; 1 451 textes identiques tels quels, 419 après
  normalisation de 5 conventions d'écriture documentées (`docs/elf-x86.md`).

### Mesuré
- Interpréteur PVX-1 après l'extension 64 bits : 126 à 131 MIPS par cœur (≈127 en 0.2.0).

### Non fait
- Aucune instruction x86-64 n'est exécutée (étape 0.4) ; aucun exécutable PS5 n'est pris en charge.

## [0.2.0] — 2026-11-25 — exploitation du matériel du PC

### Ajouté
- **Machine invitée multi-cœurs** : 1 à 8 cœurs PVX-1, contrôleur SMP (démarrage des cœurs secondaires,
  réveil), registre `CR_CORE_ID`, instructions `AMOADD`, `AMOSWAP`, `CAS`, `FENCE`, `PAUSE`, exécution
  par quanta synchronisés ; mode parallèle (un thread hôte par cœur) et mode séquentiel déterministe.
- **Barrière de synchronisation « attente active puis blocage »** : accélération mesurée ×2,5 sur 3 cœurs
  (×1,5 avec la barrière standard).
- **Module `host`** : topologie du processeur (cœurs physiques, logiques, performants / économes),
  réglage des threads (nom, priorité, sortie du mode économie d'énergie, cœur préféré / affinité),
  allocation de la RAM invitée par le système (pages larges, verrouillage, libération des pages inutilisées).
- **Profil matériel automatique** mesuré au premier lancement et sur demande ; page **Matériel** (cœurs
  invités en direct, réglages appliqués, GPU) ; section *Matériel de ce PC* dans la configuration.
- **GPU** : choix par nom ou automatique (dédié, puis mémoire dédiée) ; demande du GPU haute performance
  sur les portables NVIDIA Optimus / AMD PowerXpress.
- `ps5v-cli run --cores N [--sequential]`, `ps5v-cli bench --cores N [--quantum N]`, topologie et profil
  recommandé dans `ps5v-cli sysinfo`.
- Programmes `smp_parallel_sum` et `smp_render_demo` ; chaque programme homebrew est testé sur 1 et 4 cœurs.
- 141 tests (35 nouveaux).

### Corrigé
- La remise à zéro de la RAM invitée touchait toutes les pages (mémoire résidente inutile) : les pages
  sont désormais rendues au système.

### Non vérifié
- Exécution des réglages Windows (compilés par compilation croisée uniquement), PC à plusieurs GPU.

## [0.1.0] — 2026-11-25

### Ajouté
- **Cœur** : journalisation thread-safe (console, fichier, tampon mémoire), configuration INI validée
  (valeurs corrigées et signalées), type `Result<T>`.
- **Machine expérimentale** : mémoire invitée 32 bits paginée (R/W/X, MMIO, page 0 piégée), processeur
  pédagogique PVX-1 (59 instructions, exceptions vectorisées, double faute, trace), assembleur deux passes
  et désassembleur, contrôleur d'interruptions 16 lignes, ordonnanceur à événements par cycles avec saut
  d'inactivité (WFI), périphériques (console, minuteur, vidéo 320×180 + VSync, manette, infos système),
  appels système de test, format binaire `.pvx`.
- **Exécution** : thread d'émulation cadencé sur une fréquence cible, pause / pas à pas / arrêt, mesures
  réelles (cycles/s, instructions/s, charge), rapport de faute détaillé.
- **Diagnostic hôte** : CPU et mémoire du processus (Windows/Linux), informations système, extensions x86
  via CPUID, sonde Vulkan à l'exécution.
- **Interface Qt 6** : tableau de bord, bibliothèque, affichage, diagnostic (registres, désassemblage,
  trace, mémoire, périphériques, ordonnanceur), performances (graphiques), journal filtrable, manettes,
  fonctionnalités, à propos, fenêtre de configuration ; thème sombre original.
- **Rendu** : vue Vulkan (`QVulkanWindow`, texture du framebuffer, scène de test, temps GPU par requêtes
  timestamp, gestion UNORM/sRGB, GPU dédié privilégié, repli logiciel automatique) et vue logicielle.
- **Entrées** : manettes SDL3 (détection à chaud, vibration, LED, zone morte), clavier comme manette.
- **Outils** : `ps5v-cli` (`run`, `asm`, `disasm`, `probe`, `bench`, `sysinfo`, `features`).
- **Tests** : 106 tests CTest — unitaires, intégration, 7 programmes homebrew avec résultats attendus,
  tests de bout en bout du CLI ; test empêchant de déclarer une fonctionnalité PS5 comme implémentée.
- **Windows** : presets CMake (VS 2022, Ninja + MSVC), `windeployqt` automatique, scripts PowerShell
  (`check-env`, `build-windows`, `compile-shaders`), configuration VS Code, workflow CI Windows/Linux,
  chaîne de compilation croisée MinGW-w64.
- **Documentation** : architecture, feuille de route, limites, spécification PVX-1, informations publiques
  sur la PS5 (connu / hypothèses / inconnu), dépendances, licences.

### Non vérifié
- Compilation MSVC et exécution sous Windows (CI prête, non exécutée), GPU réels, manettes physiques.
