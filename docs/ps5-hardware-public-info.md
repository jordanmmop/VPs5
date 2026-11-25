# PlayStation 5 — informations techniques publiques

Objectif : séparer ce qui est **connu** (source officielle), ce qui relève d'**hypothèses** (sources non
officielles ou déductions) et ce qui reste **inconnu**. Rien dans ce document n'est implémenté dans
PS5 Virtual v0.1.0. Les informations ci-dessous proviennent des annonces publiques de Sony (fiche
technique et présentation technique de mars 2020) et de documentation publique d'AMD ; elles doivent être
re-vérifiées sur les sources primaires avant toute décision d'implémentation.

## 1. Connu (communiqué officiellement)

| Élément | Caractéristique annoncée |
|---|---|
| CPU | x86-64, AMD « Zen 2 », 8 cœurs / 16 threads, fréquence variable jusqu'à 3,5 GHz |
| GPU | basé sur AMD RDNA 2, 36 unités de calcul, fréquence variable jusqu'à 2,23 GHz, ~10,3 TFLOPS, accélération du lancer de rayons |
| Mémoire | 16 Go GDDR6, bus 256 bits, 448 Go/s, partagée CPU/GPU |
| Stockage | SSD intégré 825 Go, ~5,5 Go/s brut, décompression matérielle dédiée (format Kraken annoncé) |
| Audio | moteur « Tempest 3D AudioTech » |
| Vidéo | sortie HDMI, prise en charge 4K 120 Hz, sortie 8K annoncée |
| Compatibilité | rétrocompatibilité avec la majorité des jeux PS4 |
| PS5 Pro (2024) | GPU amélioré (rendu annoncé jusqu'à ~45 % plus rapide), lancer de rayons avancé, mise à l'échelle par IA, SSD 2 To |

Conséquence directe pour l'émulation : le jeu d'instructions du CPU (x86-64 + extensions Zen 2) est
publiquement documenté par AMD (*AMD64 Architecture Programmer's Manual*), de même que l'ISA des shaders
RDNA 2 (*RDNA 2 Instruction Set Architecture Reference Guide*). `ps5v-cli sysinfo` indique déjà si le CPU
hôte expose les extensions Zen 2 vérifiées (SSE4.2, AVX2, FMA3, BMI1/2, F16C, SHA…).

## 2. Hypothèses (non officielles, à vérifier)

| Hypothèse | Fondement | Comment vérifier légitimement |
|---|---|---|
| Système d'exploitation dérivé de FreeBSD, comme celui de la PS4 | Notices de licences open source publiées par Sony pour ses consoles ; documentation communautaire PS4 | Lire les notices de licences officielles de la PS5 |
| Exécutables au format ELF encapsulé, signé et chiffré (« SELF ») | Documentation communautaire de la PS4 | Hors périmètre : PS5 Virtual ne déchiffre rien. Seuls des ELF non chiffrés produits légalement seront étudiés |
| Bibliothèques système chargées dynamiquement, appels identifiés par des identifiants opaques | Travaux publics sur les émulateurs PS4 (ex. shadPS4) | Programmes de test écrits pour le projet ; aucune bibliothèque Sony utilisée |
| API graphique bas niveau propriétaire au-dessus d'un processeur de commandes RDNA 2 | Présentations publiques, pilotes AMD open source (RADV/ACO) pour RDNA 2 | Étudier les formats de paquets de commandes RDNA 2 documentés par les pilotes libres |
| Approche viable sur PC x86-64 : exécution native du code invité + émulation haut niveau (HLE) du système | Stratégie employée par les émulateurs PS4 open source | Prototype mesurable sur des ELF de test compilés pour le projet |
| Des chaînes de compilation libres peuvent produire des binaires x86-64 suivant les conventions de la plateforme (la cible `x86_64-sie-ps5` existe dans LLVM) | Code source de LLVM | Compiler des programmes autonomes (sans SDK ni bibliothèque propriétaire) et observer le format produit |

## 3. Inconnu (aucune documentation publique fiable)

- ABI exacte du noyau (numéros et sémantique des appels système), services système, ordonnancement.
- Format des paquets de commandes GPU spécifiques à la PS5, extensions propriétaires du GPU.
- Interfaces des blocs matériels personnalisés : contrôleur d'E/S et décompression, moteur audio Tempest,
  moteurs de cohérence, gestion d'énergie et de fréquence variable.
- Organisation mémoire exacte vue par les applications (adresses, mémoire directe/flexible, cohérence).
- Démarrage, hyperviseur et chaîne de sécurité — **délibérément non étudiés** (contournement exclu).

## 4. Méthode de recherche légitime
1. Sources primaires : fiches techniques Sony, manuels AMD (x86-64, Zen 2, RDNA 2), code source de pilotes
   libres (Mesa), notices de licences open source publiées par Sony.
2. Programmes de test écrits pour le projet, compilés avec des outils libres, sans SDK propriétaire.
3. Aucune analyse de firmware, de clés ou de jeux commerciaux ; aucune connexion aux services Sony.
4. Chaque comportement émulé doit être relié à une source ou à un test reproductible ; sinon il est
   documenté comme hypothèse dans ce fichier.
