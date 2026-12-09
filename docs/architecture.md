# Architecture de PS5 Virtual (v0.10.0)

## 1. Analyse de l'environnement (étape 1)

Cette première version a été développée dans un **conteneur Linux** (Ubuntu 24.04, Xeon 4 threads avec
AVX2/AVX-512, 16 Go, pas de GPU physique — Vulkan logiciel Mesa llvmpipe 1.4 sous Xvfb). Le poste Windows
de l'utilisateur n'était pas accessible : son analyse se fait avec `scripts/check-env.ps1` (puis
`ps5v-cli sysinfo`). La chaîne Windows (MSVC 2022 + Qt 6.8 LTS) est vérifiée par la CI GitHub Actions.

| Élément | Constaté ici | À vérifier sur le poste Windows |
|---|---|---|
| Compilateur C++20 | GCC 13.3, Clang 18.1 | MSVC 19.3x (VS 2022) via `vswhere` |
| CMake / Ninja | 3.28 / 1.11 | ≥ 3.21 |
| Qt 6 | 6.4.2 (Vulkan activé) | 6.8 LTS `msvc2022_64` recommandé |
| Vulkan | chargeur 1.3.275, llvmpipe | pilote GPU (vulkan-1.dll) |
| Manettes | SDL 3.4.18 compilé, aucune manette | Xbox / DualSense réelles |

## 2. Principes

1. **Séparer l'infrastructure de la cible.** Ce qui est indépendant du matériel émulé (mémoire paginée,
   ordonnanceur, interruptions, exécution cadencée, rendu, entrées, diagnostic, tests) est construit et
   validé d'abord sur une machine expérimentale entièrement spécifiée (PVX-1, [pvx1-isa.md](pvx1-isa.md)).
2. **Cœur sans Qt.** Tout `src/core`, `src/emulator`, `src/storage`, `src/compatibility`, `src/input`,
   `src/graphics` (hors `qt/`) compile sans Qt : testable en ligne de commande et réutilisable.
3. **Aucune donnée inventée.** Chaque chiffre affiché provient d'une mesure (horloges `steady_clock`,
   `GetProcessTimes`/`getrusage`, compteurs de la machine, requêtes timestamp Vulkan). Les statuts de
   fonctionnalités sont tenus dans `FeatureRegistry`, et un test empêche de déclarer « implémentée » une
   fonctionnalité PS5.
4. **Erreurs explicites.** Fautes CPU décrites (vecteur, PC, instruction, adresse), erreurs d'assemblage
   avec numéro de ligne, fichiers non pris en charge identifiés et refusés, repli logiciel du rendu.

## 3. Modules

```
                         ┌──────────────────────── src/app ────────────────────────┐
                         │  PS5Virtual (Qt)                      ps5v-cli           │
                         └───────┬────────────────────────────────────┬────────────┘
                 src/frontend    │  EmulatorBridge (QTimer, GUI)     │
                 pages, config   │                                    │
          ┌──────────────────────┼──────────────┬─────────────────────┼──────────┐
   src/graphics/qt        src/input       src/storage          src/compatibility
   Vulkan / logiciel      SDL3            bibliothèque         FeatureRegistry, FileProbe
          │                     │              │
   src/graphics (sonde Vulkan, FrameStats)     │        src/loader (ELF64) · src/x86 (Zydis)
                                               ▼
                         src/emulator/system : ExecutionController (thread, cadence)
                                               │
                                     Machine (mono-thread)
        ┌──────────────┬───────────────┬───────┴────────┬──────────────┬──────────────┐
     cpu/ PVX-1     memory/          interrupts/      scheduler/      devices        diagnostics/
     interpréteur   GuestMemory      contrôleur 16    événements      console,       HostMetrics,
     assembleur     pages 4 Kio      lignes           par cycles      minuteur,      MachineReport
     désassembleur  R/W/X + MMIO                                      vidéo, manette
                                               │
                                         src/core : Logger, Config, Result<T>
```

### Mémoire (`emulator/memory/GuestMemory`)
Espace d'adressage de 47 bits (v0.3) : sous 4 Gio, table des pages à deux niveaux (1024 × 1024 pages de
4 Kio, niveaux 2 alloués à la demande) ; au-delà, table radix à quatre niveaux de 512 entrées. Chaque page porte des permissions R/W/X ; la RAM est adossée à une allocation contiguë par
région (pointeur hôte direct pour le framebuffer) ; les pages MMIO délèguent à un `MmioDevice`. Chemin
rapide en ligne (`read<T>`/`write<T>`), accès non alignés à cheval sur deux pages validés octet par octet
avant écriture (pas d'écriture partielle). `peek`/`poke` pour le débogueur et le chargeur.

### CPU (`emulator/cpu`)
Interpréteur `switch` du jeu PVX-1 : 16 registres 64 bits, registres de contrôle (IVT, STATUS, CAUSE,
FAULT_ADDR, EPC), exceptions vectorisées avec repli en état « faute » si aucun gestionnaire, double faute
détectée, coût en cycles par instruction (table), trace circulaire optionnelle. L'assembleur deux passes et
le désassembleur partagent la table `Isa.cpp` (un test vérifie l'aller-retour pour chaque instruction).

### ELF64 et x86-64 (`loader`, `x86`)
`loader/ElfLoader` valide un ELF64 x86-64 non chiffré (lecture bornée, refus explicites) et le place en
mémoire invitée (segments, BSS, droits, `R_X86_64_RELATIVE`, RELRO). `x86/X86Disassembler` désassemble
avec Zydis ([elf-x86.md](elf-x86.md)). `x86/X86Interpreter` exécute un sous-ensemble x86-64 (blocs
décodés mis en cache et chaînés, fautes précises, refus explicite du reste) ; `x86/X86Program` fournit
l'ABI de test ; `x86/NativeRunner` exécute les mêmes programmes sur le processeur hôte (syscall → `ud2`,
piège traité par l'hôte) comme référence et pour les mesures ([x86-interpreter.md](x86-interpreter.md)).
`x86/X86System` (v0.5) ajoute la couche système minimale : M threads invités sur N cœurs exécutés par
quanta avec `emu::QuantumRunner` (le moteur SMP de la machine PVX-1, extrait et partagé), appels « noyau »
traités entre deux quanta, TLS ELF, mémoire dynamique ([x86-system.md](x86-system.md)). En v0.6, le mode
parallèle par défaut laisse les cœurs tourner librement (synchronisation traitée par le cœur appelant sous
un verrou noyau, arrêt de tous les cœurs seulement pour la carte mémoire), et `x86/X86Jit` ré-encode les
blocs fréquents en code hôte : registres invités dans les registres hôtes de même numéro, TLB logicielle
par cœur intégrée au code, blocs chaînés, budget d'instructions décompté à chaque entrée de bloc, code écrit
par une seconde vue de la mémoire (W^X) ; en v0.7 aussi le vectoriel VEX (registres `ymm` invités dans les
`ymm` hôtes), les divisions et une table de cibles indirectes pour les retours. L'interpréteur reste
l'exécutant de référence : il exécute tout ce
qui n'est pas traduit, chaque défaut de TLB et chaque faute ([x86-performance.md](x86-performance.md)).

### Commandes graphiques (`gpu`, v0.8)
`gpu/CommandProcessor` lit un tampon de commandes PVG (format inventé pour le projet,
[gpu-commands.md](gpu-commands.md)) dans la mémoire invitée, valide chaque paquet (refus explicite) et
l'exécute sur `gpu/SoftwareGpu` (référence logicielle exacte, en entiers) et/ou `gpu/VulkanGpu` (Vulkan sans
fenêtre, chargeur ouvert à l'exécution) ; en mode compare, toutes les surfaces sont comparées pixel à pixel
après chaque soumission. La couche système x86-64 lui transmet l'appel 16 ; la page Analyse x86-64 affiche
les surfaces ; `gpu/Png` les exporte.

Shaders de pixels (v0.9, [gpu-shaders.md](gpu-shaders.md)) : `gpu/ShaderIsa.h` définit le jeu d'instructions
PVS inventé ; `gpu/ShaderProgram.cpp` valide et déroule un programme et l'interprète (référence, utilisée par
`SoftwareGpu::drawProgram`) ; `gpu/SpirvShader.cpp` le traduit en mots SPIR-V que `VulkanGpu` transforme en
pipeline (images échantillonnées, *push constants*). `PRESENT` remet une surface au présentateur choisi par
l'appelant : vue « Écran » de l'interface, ou fichiers PNG pour `ps5v-cli --gpu-frames`. En v0.10, les
programmes PVS ont des branches et des boucles structurées ; `gpu/SpirvModule.h` regroupe l'écriture du
SPIR-V et l'interface commune des shaders de pixels.

RDNA 2 (v0.10, [gpu-rdna.md](gpu-rdna.md)) : `gpu/rdna/RdnaDecoder.cpp` décode le sous-ensemble gfx1030
(table d'opcodes `RdnaOpcodes.inc` produite par `scripts/rdna-opcodes.py` depuis `llvm-mc`) et le
désassemble dans la syntaxe de `llvm-objdump` ; `RdnaInterpreter.cpp` l'exécute par vagues de 32 voies
(référence, utilisée par `SoftwareGpu`) ; `RdnaSpirv.cpp` le traduit en SPIR-V, une voie par invocation,
pour `VulkanGpu`. Le paquet `LOAD_RDNA` les charge comme les programmes PVS. Shaders de calcul (v0.11) :
`LOAD_RDNA_CS` et `DISPATCH_RDNA` ; `runRdnaGroup` exécute un groupe de vagues (barrières entre vagues,
LDS, tampons sur les surfaces) ; `translateRdnaComputeToSpirv` produit un shader de calcul Vulkan par taille
de groupe (modèle « voie » à phases séparées par des barrières, ou modèle « vague » avec votes et échanges
en mémoire partagée), les surfaces étant liées comme images de stockage `R32_UINT`. Pipeline graphique
(v0.12) : `LOAD_RDNA_VS`, `LOAD_RDNA_PS` et `DRAW_RDNA` ; `runRdnaVertexWave` exécute les shaders de sommets
(exports `pos0` / `param`), `SoftwareGpu::drawRdnaPipeline` fait la fenêtre, la rastérisation à 1/256 de
pixel et les barycentriques, puis `runRdnaPixelWave` interpole (`v_interp_*`) et relève l'export `mrt0` ;
`translateRdnaGraphicsToSpirv` produit un shader de sommets Vulkan (le shader RDNA des trois sommets du
triangle, paramètres transmis en `flat`) et un shader de pixels. Scènes 3D (v0.13) : `DRAW_RDNA_3D` ;
`SoftwareGpu::clipTriangle` rejette et découpe chaque triangle (plans proche et lointain ; depuis la v0.14
aussi x et y, contre la bande de garde ou les plans de la vue selon `usesGuardBand`, polygone dessiné en
éventail), le rendu de référence teste et écrit la profondeur (`float32` dans une surface) et mélange sur les
octets (`blendPixel`), et compte le découpage (`clipStats`) ; `VulkanGpu` lit les indices dans le shader de
sommets, copie chaque surface de profondeur dans une image `D32_SFLOAT` le temps du dessin et relève les
statistiques de découpage du pipeline ; le mode `compare` mesure la profondeur en ulp. v0.14 :
`DRAW_RDNA_MRT` (cibles 0 à 7) ; `frontFacing` élimine les faces après découpage ; un shader de pixels qui
exporte `mrtz` fait passer le test de profondeur après lui ; côté Vulkan, une passe de rendu par masque de
cibles, `cullMode` / `frontFace` dans l'état du pipeline et `FragDepth` dans le shader traduit. v0.15 :
`drawRdnaPipeline` fait la première passe (sommets, découpage, faces) sur un thread, range les sous-triangles
par tuiles d'écran et dessine les tuiles sur plusieurs threads hôtes (`std::jthread`), chaque tuile dans
l'ordre du dessin, ses vagues regroupant les fragments de plusieurs sous-triangles tant qu'aucun pixel ne
revient (images identiques quel que soit le nombre de threads), ses tableaux gardés d'un dessin à l'autre ;
`image_sample*` lit l'échantillonneur de
l'emplacement (mots 4 à 7 du descripteur, porté par les bits 12..8 du mot de texture du paquet) ; `VulkanGpu`
crée un `VkSampler` par état et le lie à côté des textures. v0.16 : les programmes RDNA chargés sont
pré-décodés (`RdnaProgram::fast` : les instructions vectorielles fréquentes calculées pour 32 voies d'un coup,
images identiques au chemin générique) ; la rastérisation de la référence se fait par quads 2 × 2 (fonctions
d'arête avancées par pas entiers), les vagues de pixels prennent des quads entiers avec leurs voies
auxiliaires (actives après `s_wqm_b32`, exports ignorés), et `image_sample` calcule son niveau de détail sur
chaque quad ; les textures ont jusqu'à 16 niveaux empilés dans une surface, que `VulkanGpu` recopie dans
une `VkImage` à plusieurs niveaux. v0.17 : la première passe de `drawRdnaPipeline` passe elle aussi sur les
threads quand le dessin est long (vagues de sommets, séries de triangles consécutifs remises dans l'ordre,
répartition en tuiles par bandes de rangées) ; les quads d'une rangée sont bornés par les fonctions d'arête
avant d'être visités ; un shader de pixels qui ne voit pas ses quads (`RdnaProgram::quadLanes` faux) reçoit
des vagues des seuls pixels ombrés, sans voies auxiliaires ; les images ne changent pas au bit près. Les
shaders de pixels peuvent échanger des valeurs dans leurs quads (`DPP quad_perm`, `ds_swizzle_b32` en mode
quad : `RdnaProgram::quadExchange`) ; `RdnaSpirv` les traduit par `OpGroupNonUniformQuadBroadcast` (SPIR-V 1.3)
et `VulkanGpu` crée une instance Vulkan 1.1 quand le chargeur l'offre, vérifie les opérations de quad en
fragment du périphérique et refuse sans elles un tel dessin ; `image_sample_d` passe ses dérivées à
`OpImageSampleExplicitLod` (`Grad`).

### Temps et événements (`emulator/scheduler`, `system/Machine`)
L'horloge de référence est le compteur de cycles invité. `Machine::run(n)` exécute le CPU jusqu'au
prochain événement (`Scheduler::nextEventCycle`), déclenche les événements dus (minuteur, VSync), et
**saute** le temps d'inactivité quand le CPU attend une interruption (`WFI`). Les événements périodiques
sont reprogrammés relativement à leur échéance (pas de dérive).

### Exécution cadencée (`system/ExecutionController`)
Un thread dédié exécute des tranches de 1 ms de temps invité et dort quand l'invité est en avance sur
l'horloge hôte ; en cas de retard > 100 ms la référence est réinitialisée (pas de rattrapage brutal).
L'UI lit des instantanés (`MachineSnapshot`) sous verrou. Mesures sur fenêtres de 0,5 s : cycles/s,
instructions/s, charge du thread. Sous Windows, `timeBeginPeriod(1)` est utilisé pendant l'exécution.

### Multi-cœurs et matériel hôte (`system/Machine`, `host`)
1 à 8 cœurs PVX-1 partagent la mémoire. Ils avancent par quanta (10 000 cycles par défaut, ou jusqu'au
prochain événement) ; entre deux quanta, le coordinateur (thread du cœur 0) traite les événements, les
demandes SMP et les conditions d'arrêt. En mode parallèle, les cœurs 1..n-1 tournent sur des threads
dédiés synchronisés par une barrière à attente active (`SpinBarrier`). Les accès MMIO sont sérialisés,
l'état du contrôleur d'interruptions est atomique, les fautes mémoire sont mémorisées par thread.
Le module `host` fournit la topologie CPU, le réglage des threads et l'allocation de la RAM invitée ;
`HardwareProfile` dérive les réglages recommandés d'une mesure réelle. Voir [hardware.md](hardware.md).

### Rendu (`graphics`, `graphics/qt`)
- Le contrôleur vidéo copie le framebuffer invité (320×180, mots `0xAARRGGBB`) à chaque VSync.
- `VulkanRenderView` : `QVulkanWindow` + rendu d'un triangle plein écran ; texture `B8G8R8A8` mise à jour
  via un tampon de transfert par image en vol, barrières explicites ; mode « scène de test » procédurale
  quand aucune image invitée n'existe ; requêtes timestamp pour le temps GPU ; préférence pour une chaîne
  d'échange UNORM (texture sRGB sinon, pour éviter un double gamma) ; GPU dédié privilégié.
- Erreurs : instance impossible → repli logiciel immédiat ; fenêtre invalide après 2,5 s ou perte du GPU →
  signal `renderingFailed` → bascule logicielle ; perte du périphérique logique → reconstruction par Qt.
- `SoftwareRenderView` : QPainter, temps de dessin mesuré.

### Entrées (`input`)
`GamepadManager` (SDL3) : détection à chaud, boutons/axes normalisés sur la disposition « South/East/West/
North », vibration, LED ; zone morte radiale. Le clavier peut compléter la manette. L'état est transmis aux
registres MMIO de la machine (l'IRQ manette est levée sur le thread d'émulation).

## 4. Difficultés techniques majeures (vers une vraie émulation PS5)

| Difficulté | Pourquoi | Approche envisagée |
|---|---|---|
| CPU x86-64 Zen 2, 8 cœurs / 16 threads | Interpréter du x86-64 complet serait trop lent | Exécution native sur hôte x86-64 + interception des appels système/bibliothèques (méthode des émulateurs PS4 existants), ou recompilation dynamique ; détecter les extensions requises (déjà fait via CPUID) |
| Système d'exploitation propriétaire | ABI, appels système et bibliothèques non documentés publiquement | HLE progressive guidée par des programmes de test écrits pour le projet ; documentation des hypothèses |
| GPU RDNA 2 personnalisé | Processeur de commandes et ISA des shaders | Traduction des paquets de commandes vers Vulkan, recompilation ISA RDNA 2 → SPIR-V (ISA RDNA 2 publiée par AMD) |
| Exécutables chiffrés et signés | Clés détenues par le matériel | **Hors périmètre** : uniquement des exécutables non chiffrés produits légalement |
| Performances | Cohérence mémoire, synchronisation CPU/GPU, 16 threads | Mesures systématiques avant optimisation |

## 5. Limites de faisabilité
Exécuter des jeux commerciaux suppose leur déchiffrement, que le projet exclut. La compatibilité visée à
moyen terme concerne donc des programmes non chiffrés : programmes de test du projet et homebrew dont la
distribution est autorisée. Voir [limitations.md](limitations.md) et [roadmap.md](roadmap.md).
