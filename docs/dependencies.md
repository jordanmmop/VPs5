# Dépendances

Politique : utiliser le paquet installé si CMake le trouve, sinon télécharger une version **épinglée**
(`cmake/Dependencies.cmake`). `-DPS5V_FETCH_DEPS=OFF` interdit tout téléchargement.

| Dépendance | Version | Utilité | Obtention | Licence |
|---|---|---|---|---|
| Qt (Core, Gui, Widgets) | ≥ 6.4 (CI : 6.8.3 LTS Windows, 6.4.2 Ubuntu 24.04) | interface, `QVulkanWindow` | installée par l'utilisateur | LGPL-3.0 (liaison dynamique) |
| SDL | 3.4.18 (archive officielle, SHA-256 `9c75cf16…34a3`) | manettes Xbox/DualSense/génériques, vibration, LED | FetchContent (statique) ou paquet `SDL3` | zlib |
| GoogleTest | 1.17.0 (tag `v1.17.0`) | tests unitaires et d'intégration | FetchContent ou paquet `GTest` | BSD-3-Clause |
| Vulkan-Headers | 1.4.335 (tag `v1.4.335`) | en-têtes Vulkan (le chargeur vient du pilote) | `find_package(Vulkan)` ou FetchContent | Apache-2.0 / MIT |
| Zydis (+ Zycore) | 4.1.1 (tag `v4.1.1`, sous-module `dependencies/zycore`) | décodage, désassemblage et (v0.6) encodeur, requis par la recompilation dynamique (un paquet Zydis système doit avoir été compilé avec l'encodeur ; non vérifié) | FetchContent (statique) ou paquet `Zydis` | MIT |
| glslang (outil) | 15.x | régénérer le SPIR-V (`scripts/compile-shaders.*`) — **pas requis pour compiler** | Vulkan SDK / `glslang-tools` | BSD-3 / Apache-2.0 |

Pourquoi ces choix :

- **Pas de lien avec le Vulkan SDK** : `vulkan-1.dll` est fourni par le pilote GPU. Le moteur Qt le charge
  dynamiquement, et `graphics/VulkanProbe` comme `gpu/VulkanGpu` (v0.8) l'ouvrent avec `LoadLibrary`/`dlopen`. Un poste sans Vulkan démarre
  donc quand même (repli logiciel).
- **SDL3 en statique** : pas de DLL supplémentaire à distribuer. Seul le sous-système manette est utilisé
  (audio, rendu, GPU, caméra désactivés à la compilation).
- **Zydis plutôt qu'un décodeur maison** : x86-64 compte des milliers de formes d'instructions ; Zydis est
  maintenu, complet (jusqu'à AVX-512), en C sans dépendance, et sa sortie est vérifiée contre
  `llvm-objdump` par les tests ([elf-x86.md](elf-x86.md)). Ses en-têtes sont inclus comme en-têtes système
  (pas d'avertissements du projet sur du code tiers).
- **SPIR-V embarqué** (`src/graphics/shaders/generated/*.h`, généré depuis les `.vert/.frag`) : aucune
  dépendance au compilateur de shaders pour compiler le projet.

Programmes x86-64 de test : Clang / LLD / llvm-objdump 18.1.3 (`scripts/build-x86-tests.sh`) et encodages du
test différentiel : llvm-mc 18.1.3 (`scripts/gen-x86-diff-cases.py`) — **pas requis pour compiler** : les
binaires, les listings de référence et la table des cas sont versionnés.

Outils vérifiés dans l'environnement de développement de cette version : GCC 13.3, Clang 18.1, CMake 3.28,
Ninja 1.11, Qt 6.4.2, Mesa 25.2 (llvmpipe, Vulkan 1.4), MinGW-w64 GCC 13 (compilation croisée Windows,
`cmake/toolchains/mingw-w64-x86_64.cmake`). La chaîne Windows de référence (MSVC 2022 + Qt 6.8.3, installé
par `aqtinstall`) est décrite dans `.github/workflows/ci.yml` ; elle n'a pas encore pu être exécutée
(voir [limitations.md](limitations.md)).
