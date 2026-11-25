# Licences

## Code de PS5 Virtual
Aucune licence n'a encore été choisie pour le code du projet : ce choix appartient au propriétaire du
dépôt. Tant qu'aucun fichier `LICENSE` n'est ajouté, le code n'est pas sous licence libre.
Points à considérer : compatibilité avec la LGPL de Qt (liaison dynamique conservée), et avec la licence
d'éventuels projets dont on s'inspirerait plus tard (ex. émulateurs GPL).

## Composants tiers

| Composant | Version | Licence | Utilisation |
|---|---|---|---|
| Qt (Core, Gui, Widgets) | ≥ 6.4 | LGPL-3.0 (ou commerciale) | interface ; liaison dynamique, DLL distribuées telles quelles par `windeployqt` |
| SDL | 3.4.18 | zlib | manettes ; liaison statique |
| GoogleTest | 1.17.0 | BSD-3-Clause | tests uniquement (non distribué) |
| Vulkan-Headers | 1.4.335 | Apache-2.0 / MIT | en-têtes à la compilation |
| Chargeur Vulkan | fourni par le pilote GPU | Apache-2.0 | chargé à l'exécution, non distribué |
| glslang | 15.x | BSD-3-Clause / Apache-2.0 | outil optionnel de génération du SPIR-V |

Le SPIR-V embarqué (`src/graphics/shaders/generated/`) est généré à partir des shaders GLSL du projet.

## Ressources
Aucune ressource graphique, sonore, police ou logo propriétaire n'est utilisée. L'icône de l'application
est dessinée à l'exécution (`frontend/Theme.cpp`). Les programmes de `tests/homebrew/` ont été écrits pour
le projet.
