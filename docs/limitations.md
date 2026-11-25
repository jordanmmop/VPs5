# Limitations actuelles (v0.3.0)

## Ce que PS5 Virtual ne fait pas
- **Aucun logiciel PS5 ne peut être exécuté.** Il n'y a ni exécution de code x86-64, ni chargeur
  d'exécutables PS5, ni système d'exploitation invité, ni GPU RDNA 2, ni audio, ni stockage émulés.
- Le seul processeur exécuté est **PVX-1**, un jeu d'instructions inventé pour le projet (voir `pvx1-isa.md`).
- Le code x86-64 est **analysé, pas exécuté** : le chargeur ELF64 accepte uniquement des exécutables
  x86-64 non chiffrés, liés statiquement ou PIE sans bibliothèque dynamique (les programmes de test du
  projet) ; le désassembleur Zydis les décode. Voir [elf-x86.md](elf-x86.md).
- L'ABI des programmes x86-64 de test (appels système 0/1/2) est inventée pour le projet : ce n'est pas
  l'ABI de la PS5.
- Aucun déchiffrement, aucune clé, aucun firmware, aucune connexion PSN : ces points sont **hors
  périmètre** et ne seront pas implémentés.

## Vérifications effectuées et non effectuées

| Vérification | Résultat |
|---|---|
| Compilation Linux GCC 13.3 (Debug et Release, `-Wall -Wextra -Wconversion…`, 0 avertissement) | faite |
| 161 tests CTest (unitaires, intégration, homebrew, CLI) sous Linux, Debug et Release | **tous réussis** |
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
