# Journal des changements

Format inspiré de *Keep a Changelog*. Versions selon SemVer (0.x : API instable).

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
