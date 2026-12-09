# Limitations actuelles (v0.10.0)

## Ce que PS5 Virtual ne fait pas
- **Aucun logiciel PS5 ne peut être exécuté.** Il n'y a ni chargeur d'exécutables PS5, ni système
  d'exploitation invité, ni GPU RDNA 2, ni audio, ni stockage émulés.
- L'interpréteur x86-64 n'exécute qu'un **sous-ensemble défini** (230 mnémoniques : entiers, BMI, AVX/AVX2/FMA
  en VEX, atomiques, FS/GS), en mode utilisateur 64 bits, pour les programmes de test du projet, sur 1 à 8
  cœurs invités. Toute autre instruction est refusée explicitement. Voir [x86-interpreter.md](x86-interpreter.md)
  et [x86-system.md](x86-system.md).
- La **recompilation dynamique** (active par défaut sur un hôte x86-64) traduit les instructions entières,
  atomiques, BMI, vectorielles VEX (AVX/AVX2/FMA), les divisions et les retours ; elle n'a été validée que
  sur les programmes et les formes d'instructions du projet, et seulement sous Linux. Voir
  [x86-performance.md](x86-performance.md).
- La couche système (ABI de test v3 : mémoire, horloge, TLS, threads, futex, commandes graphiques) est une
  convention inventée pour le projet, sans signaux, fichiers ni réseau.
- Le **processeur de commandes graphiques** (v0.8) exécute un format inventé pour le projet : surfaces RGBA8,
  effacements, copies, transferts et triangles en aplat ou interpolés ; ni mélange, ni profondeur ; soumission
  synchrone. Voir [gpu-commands.md](gpu-commands.md).
- Les **shaders de pixels** (v0.9) utilisent un jeu d'instructions inventé, en ligne droite (pas de branches
  dynamiques), sans shaders de sommets, sans filtrage ni mipmaps ; l'affichage montre l'image relue (pas de
  chaîne d'échange Vulkan). Les flottants peuvent différer d'un GPU à l'autre (dénormaux, division, racine,
  interpolation) : écart **mesuré**, pas garanti. Images comparées sur llvmpipe seulement. Voir
  [gpu-shaders.md](gpu-shaders.md). Depuis la v0.10 : branches et boucles structurées, pire cas borné.
- Le **sous-ensemble RDNA 2** (v0.10, calcul en v0.11, pipeline graphique en v0.12, scènes 3D en v0.13,
  faces et cibles multiples en v0.14, tuiles et échantillonnage en v0.15, quads et mipmaps en v0.16, échanges
  dans les quads et `image_sample_d` en v0.17) suit l'ISA publique d'AMD (gfx1030) pour des shaders de
  pixels, de calcul et de sommets **écrits pour le projet** et compilés par LLVM — pas de shaders PS5 ; la **bande de
  garde** (découpage en x et y) suit la règle de llvmpipe (sans profondeur et avec une seule cible), pas
  celle du matériel, que choisit le pilote ; profondeur `float32` seulement, à garder dans [0, 1] (la copie
  vers l'image `D32_SFLOAT` de Vulkan la borne ; `mrtz` est bornée, NaN → 0 par choix du projet) ; une
  surface utilisée comme profondeur est ensuite comparée en float en mode `compare` ; ni stencil, ni
  décalage de profondeur, un seul mode de mélange pour toutes les cibles, pas de masque d'écriture par
  cible ni de multi-échantillonnage ; toute cible liée doit être exportée par le shader ; rendu de
  référence par tuiles sur plusieurs threads hôtes depuis la v0.15 (accélération mesurée en 1280 × 720,
  aucune sur les petites cibles) ; échantillonnage (v0.15) de textures RGBA8 2D, à plusieurs niveaux
  depuis la v0.16 (empilés dans une surface par le programme invité, sans génération de mipmaps), sans
  filtrage anisotrope ni comparaison, au plus proche en miroir différent de llvmpipe sur les bords exacts des
  texels, bilinéaire à ±1 de llvmpipe ; niveau de détail (v0.16) défini par le projet (dérivées grossières
  d'un quad, `log2` exact), différent de llvmpipe près des seuils entre niveaux ; voies auxiliaires des quads
  actives seulement après `s_wqm_b32` ; échanges entre voies d'un shader de pixels limités au quad (v0.17 :
  `DPP quad_perm` sur toutes les rangées, `ds_swizzle_b32` en mode quad, sans branchement dans le même
  shader ; Vulkan 1.1 et ses opérations de quad en fragment exigés), dérivées données (`image_sample_d`) mais
  pas de comparaison de profondeur (`image_sample_c` refusé), dérivées de valeurs interpolées à l'écart de
  l'interpolation de chaque moteur (jusqu'à ~0,013 sur les petits triangles en perspective) ; 8 paramètres au
  plus, export
  compressé refusé ; pas de mémoire par adresse (`global_*`, `flat_*`, `s_load_*`), de tampons indexés ou formatés, de
  DPP8 / SDWA ni de wave64 ; opérations entre voies seulement dans un groupe d'une vague (llvmpipe n'offre
  pas de sous-groupes de 32) ; LDS limitée à 32 Kio ; accès mémoire non alignés non pris en charge ;
  descripteurs de texture et de tampon au format du projet ; sémantique écrite d'après la documentation et
  **non vérifiée sur un vrai GPU RDNA 2**. Voir [gpu-rdna.md](gpu-rdna.md).
- Le chargeur ELF64 accepte uniquement des exécutables x86-64 non chiffrés, liés statiquement ou PIE sans
  bibliothèque dynamique. Voir [elf-x86.md](elf-x86.md).
- L'**exécution native** (référence et mesures) n'est **pas isolée** : réservée aux programmes de test.
- L'ABI des programmes x86-64 de test (appels système 0/1/2) est inventée pour le projet : ce n'est pas
  l'ABI de la PS5.
- Aucun déchiffrement, aucune clé, aucun firmware, aucune connexion PSN : ces points sont **hors
  périmètre** et ne seront pas implémentés.

## Vérifications effectuées et non effectuées

| Vérification | Résultat |
|---|---|
| Compilation Linux GCC 13.3 (Debug et Release, `-Wall -Wextra -Wconversion…`, 0 avertissement) | faite |
| 316 tests CTest (unitaires, intégration, homebrew, CLI) sous Linux, Debug, Release et interface | **tous réussis** (311 exécutés ; les cinq mesures de débit, shaders PVS, RDNA 2, calcul RDNA 2, rendu de référence 3D et échanges dans les quads, sont sautées sauf `PS5V_SHADER_BENCH=1`) |
| Sous-ensemble RDNA 2 : décodage contre `llvm-objdump` (4 586 + 462 instructions), 7 shaders contre le modèle de leur source et contre Vulkan, programmes aléatoires du sous-ensemble, programme `rdna` recalculé en Python | **identiques** (llvmpipe) ; écarts mesurés et expliqués pour rcp / rsq / sqrt et la couleur interpolée ; pas de vrai GPU RDNA 2 |
| Shaders de calcul RDNA 2 (v0.11) : 6 shaders contre le modèle de leur source et contre Vulkan, programmes aléatoires en vagues de calcul, programme `compute` recalculé en Python | **identiques** (llvmpipe) ; pas de vrai GPU RDNA 2 |
| Pipeline graphique RDNA 2 (v0.12) : 6 shaders contre le modèle de leur source, images de référence contre Vulkan, écart d'interpolation, programme `graphics` recalculé en Python | référence **identique** aux modèles et à Python ; Vulkan (llvmpipe) : couverture identique, couleurs identiques à w = 1 et ±1 en perspective, interpolation à 1,46 ulp en moyenne (w = 1) ; pas de vrai GPU RDNA 2 |
| Scènes 3D RDNA 2 (v0.13) : découpage (20 000 triangles, arêtes partagées), mélange (2²⁴ cas), comparaisons, scènes contre un modèle C++, dessin indexé, programme `scene3d` recalculé en Python, Vulkan contre référence (couleur, profondeur, statistiques de découpage), 5 contre-épreuves | référence **identique** au modèle et à Python (couleur, profondeur, comptes de découpage) ; Vulkan (llvmpipe) : couleurs à ±1 (2 au plus), profondeur à 547 ulp en moyenne (1,57 contre les positions non accrochées), découpage identique triangle par triangle dans le cône de vue ; contre-épreuves détectées ; pas de vrai GPU RDNA 2 |
| Faces, bande de garde, cibles multiples (v0.14) : découpage en x et y (20 000 triangles, deux modes), orientation (100 000 triangles), cubes dans les 4 modes d'élimination, 8 cibles et `mrtz` contre un modèle C++, comptes de primitives contre Vulkan partout (1 998 triangles), programme `gbuffer` recalculé en Python, 11 refus, débit mesuré, 8 contre-épreuves | référence **identique** au modèle et à Python ; Vulkan (llvmpipe) : primitives en sortie du découpage **égales** dans 466 dessins sur 466 et 495 sur 495 avec élimination, couleurs à ±2, profondeur de `mrtz` à 0,0051 au plus ; contre-épreuves détectées ; pas de vrai GPU RDNA 2 |
| Tuiles et échantillonnage (v0.15) : 10 dessins × 10 réglages de tuiles (1 à 8 threads, tuiles de 8 à 1024) contre la référence d'un thread, erreur d'une vague, 18 états d'échantillonneur × 6 jeux de coordonnées contre un modèle C++, `image_sample_l` / `_lz`, `s_wqm_b32` seul, programme `sampling` recalculé en Python, 14 refus au chargement et 5 refus de paquets, débit de 1 à 4 threads et contre la v0.14, 21 contre-épreuves | **100 images identiques** au bit près ; référence **identique** au modèle et à Python ; Vulkan (llvmpipe) : au plus proche identique sauf en miroir sur les bords exacts des texels (7 722 pixels sur 15 360), bilinéaire à ±1 ; ×3,38 à ×3,98 de 1 à 4 threads en 1280 × 720 (4 threads matériels), rien en 64 × 48 ; contre-épreuves détectées ; pas de vrai GPU RDNA 2 |
| Quads, mipmaps et pré-décodage (v0.16) : 36 dessins pré-décodés contre le chemin générique, programmes et interpolation aléatoires, quads contre la rastérisation par pixel (3 000 triangles), voies auxiliaires, chaîne de niveaux, 72 images à niveaux contre un modèle C++, seuils du niveau le plus proche, programme `mipmaps` recalculé en Python, 3 refus de paquets, écart avec llvmpipe, débit contre le chemin générique et contre le binaire d'avant les quads, 25 contre-épreuves | **identiques** au bit près (images, modèle, Python) ; gain ×1,19 à ×1,72 sur un thread ; quads ×1,14 à ×1,41 du temps en 64 × 48, ×0,83 à ×1,04 en 1280 × 720 ; llvmpipe : même niveau sauf aux seuils exacts k + 0,5, λ à 0,047 près entre niveaux ; contre-épreuves détectées ; pas de vrai GPU RDNA 2 |
| Rastérisation et échanges dans les quads (v0.17) : hachage des 144 images du banc contre le binaire de la v0.16, 168 rendus par tuiles (1 à 8 threads, première passe parallèle), arrondi et conversion sans bibliothèque C, dérivées et mode exact contre un modèle C++ (3 scènes, 4 cibles), `image_sample_d` contre le modèle (672 120 pixels), rendu indépendant des vagues et des threads, 11 refus, Vulkan sans opérations de quad, programme `derivatives` recalculé en Python, écart avec llvmpipe, débit, 22 contre-épreuves | **identiques** au bit près (images v0.16, modèle, Python) ; gain ×1,21 à ×2,20 ; llvmpipe : dérivées fines de f et mode exact identiques, dérivées de u interpolé à 0,013 près sur de petits triangles, `image_sample_d` à 2 près ; 21 contre-épreuves détectées, une équivalente ; pas de vrai GPU RDNA 2 |
| Commandes graphiques : Vulkan (llvmpipe) contre référence logicielle, 400 scènes aléatoires (52,8 M pixels) et programme `gpu` | **identiques** en aplat ; écart ≤ 1 en interpolé ; GPU réels non testés |
| Shaders : chaque instruction seule (bit à bit), 1 000 programmes entiers et 1 000 flottants « exacts » aléatoires, programme `shaders` (sortie recalculée en Python), `spirv-val` sur 1 001 modules | **identiques** (llvmpipe) ; flottants avec division, racine ou interpolation : écart mesuré (0,04 % des pixels) ; GPU réels non testés |
| Recompilation dynamique contre interpréteur seul : 23 programmes × statique/PIE × 2 configurations (sortie, instructions, registres, empreinte mémoire) ; 385 formes traduites comparées au processeur hôte (1,96 M exécutions en campagne longue) ; `--jit-verify` sur les 32 binaires de la v0.7, sur `graphics` (v0.12), sur `scene3d` (v0.13) et sur `gbuffer` (v0.14) ; contre-épreuves (défauts injectés détectés) | **identiques** (Linux) ; repli sans mappage double également testé |
| Threads x86-64 multi-cœurs : sorties exactes sur 1 à 8 cœurs, parallèle et séquentiel ; 300 exécutions parallèles ; contre-épreuve d'atomicité | **réussis** |
| Interpréteur x86-64 : 8 programmes de test + benchmark, sorties exactes ; 333 formes d'instructions comparées au processeur hôte (6,66 M exécutions en campagne longue) | **identiques** |
| Exécution native des programmes de test (Linux) | faite ; chemin Windows (gestionnaire d'exceptions vectorisé) **compilé, non exécuté** |
| Désassemblage x86-64 comparé à `llvm-objdump` 18 (8 programmes, 1 870 instructions) | **identique** (adresses, longueurs, texte après normalisation des seules conventions d'écriture) |
| Chargeur ELF64 sur des fichiers tronqués / corrompus / non pris en charge | refus explicites, aucun plantage |
| Interface Qt 6.4 + Vulkan logiciel (llvmpipe) sous Xvfb, captures de chaque page | faite |
| Compilation croisée **Windows x64** (MinGW-w64 GCC 13, cœur + CLI + tests + Zydis, sans Qt) | faite, 0 avertissement — valide les chemins Win32 (`GetProcessTimes`, `RtlGetVersion`, `LoadLibrary`, `timeBeginPeriod`…) |
| Exécution des binaires Windows sous Wine | **impossible** : Wine 9.0 plante sur un simple « hello world » dans l'environnement de développement |
| Compilation **MSVC 2022** + Qt 6.8 et exécution sous Windows 10/11 | **non vérifiée** : le workflow `.github/workflows/ci.yml` est prêt, mais les exécutions GitHub Actions de ce dépôt échouent au démarrage (`startup_failure`, aucun job créé, y compris avec uniquement des actions officielles GitHub) — à vérifier dans *Settings → Actions → General* et la facturation du compte |
| Rendu Vulkan sur un GPU réel (NVIDIA / AMD / Intel) | non testé |
| Multi-cœurs invité en parallèle (jusqu'à 8 threads hôte) | fait sous Linux : 141 tests, répétitions sans échec, accélération mesurée ×2,5 sur 3 cœurs |
| Réglages Windows des threads, topologie hybride, pages larges, choix du GPU sur PC à plusieurs GPU | **compilés uniquement** (MinGW) ; non exécutés sur Windows |
| Manettes physiques Xbox / DualSense | non testées (SDL3 initialisé, aucune manette disponible) |

## Limites techniques connues
- Espace d'adressage invité de 47 bits (comme l'espace utilisateur x86-64) ; le processeur PVX-1 n'utilise
  que les adresses sous 4 Gio, les programmes x86-64 sont chargés au-delà (PIE à `0x8_0000_0000`).
- Chargeur ELF64 : seule la relocation `R_X86_64_RELATIVE` est appliquée ; pas de TLS, pas de liaison
  dynamique, pas de symboles. Le listing de l'interface est limité à 50 000 instructions.
- Interpréteur x86-64 seul : 50 à 75 fois plus lent que l'exécution native (≈ 130 MIPS par cœur en Release) ;
  propagation des NaN avec deux opérandes NaN non vérifiée. Avec la recompilation dynamique, le code traduit
  reste 2,3 (`benchmark`) à 7 fois (`calls`, riche en appels) plus lent que le natif : chaque accès mémoire
  passe par un contrôle de TLB logiciel ; les chaînes, `syscall` et les registres `ah`–`dh` restent
  interprétés ; un cache de code par cœur (le partage a été mesuré et non retenu).
- Multi-cœur : accélération ×3,9 sur 4 cœurs pour du calcul (interpréteur seul), mais ralentissement pour une
  charge dominée par la contention (comme sur le vrai processeur : voir [x86-performance.md](x86-performance.md)) ;
  ne pas configurer plus de cœurs invités que de threads hôtes. Avec le code traduit, un programme très court
  (`parallel` : 5 ms) n'accélère plus au-delà de 2 cœurs (coûts fixes).
- Arrêt de tous les cœurs (carte mémoire, fin du processus) : pris en compte à la sortie du code traduit, donc
  jusqu'à un quantum (20 000 instructions par défaut) plus tard.
- L'exécution native de référence ne gère ni threads, ni futex, ni TLS (refus explicite).
- Interpréteur simple (`switch`) : ~127 MIPS par cœur invité en Release sur le Xeon 2,1 GHz de
  développement, ~330 MIPS au total sur 4 cœurs (`ps5v-cli bench --cores 4`).
- Les cœurs invités se synchronisent par quanta (10 000 cycles par défaut) : temps des périphériques
  approximé à cette précision pour les cœurs secondaires, interruptions livrées au cœur 0 uniquement.
- Une seule manette invitée (la première détectée) ; pas de pavé tactile, gyroscope ni gâchettes adaptatives.
- Framebuffer invité fixe 320×180 ; résolution et formats non configurables.
- `QVulkanWindow::grab()` (relecture de la chaîne d'échange) inverse R et B sur certaines versions de Qt :
  les captures de cadre utilisent donc en priorité la capture du système de fenêtres.
- La vue Vulkan rend en continu au rythme de la synchronisation verticale tant qu'elle est visible.
- Les modifications de RAM / horloge / VSync / trace redémarrent le programme en cours.
- Le dossier des programmes est lu à plat (pas de sous-dossiers).

## Blocages et méthode proposée
| Blocage | Nature | Méthode légitime |
|---|---|---|
| ABI système PS5 non documentée | information indisponible | programmes de test compilés pour le projet, documentation des hypothèses (`ps5-hardware-public-info.md`) |
| Exécutables commerciaux chiffrés | légal | hors périmètre ; travail limité aux ELF non chiffrés produits légalement |
| Vérification Windows/MSVC | environnement | activer GitHub Actions sur le dépôt, ou lancer `scripts\build-windows.ps1` sur le poste Windows |

## Marques
« PlayStation » et « PS5 » sont des marques de Sony Interactive Entertainment. Le nom du projet décrit son
objectif ; le projet n'est ni affilié à Sony ni approuvé par Sony. Le choix d'un nom distinct peut être
envisagé avant toute diffusion publique.
