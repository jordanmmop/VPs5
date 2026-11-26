# Performances de l'exécution x86-64 (v0.6)

Étape 0.6 : rendre l'exécution des programmes de test x86-64 plus rapide, **en mesurant d'abord** et en
n'adoptant une technique que si le gain mesuré le justifie. Tout ce qui suit concerne les programmes de test
du projet (ABI de test inventée, [x86-system.md](x86-system.md)) : aucun logiciel PS5 n'est exécuté.

## Méthode

- Hôte des mesures : Intel Xeon 2,3 GHz, 4 threads matériels, Linux, compilation Release (`-O3`).
- Temps : `ps5v-cli x86run <programme> --quiet` (temps mesuré par l'émulateur, du point d'entrée à la fin),
  **médiane de 5 exécutions** (min et max relevés ; script de mesure hors dépôt).
- Instructions hôte par instruction invitée : `valgrind --tool=callgrind` sur tout le processus
  (chargement compris), divisé par le nombre d'instructions invitées exécutées.
- Programmes : `benchmark` (crible, hachage, produit scalaire ; 59,9 M instructions, 1 thread),
  `parallel` (8 threads de calcul indépendants, 56 M instructions), `threads` (8 threads qui se disputent un
  compteur atomique et un mutex à futex ; ≈ 0,9 M instructions, dominé par la synchronisation).

## 1. Profils de référence (interpréteur v0.5)

| Programme | Instructions hôte par instruction invitée | Observation |
|---|---|---|
| `benchmark` | 157 (callgrind, RelWithDebInfo) | décodage d'opérandes génériques, calcul des drapeaux, aiguillage par mnémonique |
| `parallel` | 147 | idem ; sur 4 cœurs en mode synchronisé, **35 %** du temps des cœurs passé aux barrières |
| `threads` | 196 | sur 4 cœurs : 213 quanta sur 253 coupés par un appel différé ; 0,037 s d'attente aux barrières pour 0,055 s d'exécution, contre 0,008 s au total sur 1 cœur |

Conclusions : le coût de l'interpréteur par instruction domine les programmes de calcul ; pour `threads`,
c'est le passage par les tours synchronisés (deux barrières par quantum) à chaque appel de synchronisation.

## 2. Synchronisation et changement de thread

### Ce qui a été changé

1. **Instructions atomiques** : `lock add/sub/and/or/xor/inc/dec`, `xadd`, `xchg` font une seule opération
   atomique matérielle (`fetch_add`, `fetch_and`, `exchange`...) au lieu d'une boucle de comparaison-échange.
   `threads`, 4 cœurs : temps d'exécution des cœurs 0,055 s → 0,035 s.
2. **Cœurs libres (nouveau mode parallèle par défaut)** : chaque cœur tourne sans barrière. Les appels de
   synchronisation (futex, attente de thread, `yield`, fin de thread) sont traités aussitôt par le cœur
   appelant sous un verrou noyau, puis le cœur prend un autre thread prêt. Tous les cœurs ne sont arrêtés
   (au bloc de base suivant) que pour les appels qui changent la carte mémoire : `map`, `unmap`, `protect`,
   création de thread. Le budget d'instructions reste exact (réservation atomique par quantum). Le mode
   synchronisé de la v0.5 reste disponible (`--lockstep`) pour comparaison.
3. **Appels qui ne bloquent pas, traités dans l'interpréteur** : `futex_wake`, `futex_wait` dont le mot a
   déjà une autre valeur (réponse -11 : le mot a bien été lu avec une autre valeur pendant l'appel) et
   `yield` sans autre thread prêt sont servis pendant l'appel lui-même, sans couper le quantum ni copier l'état.
4. Plus petits : vidage de la TLB de l'interpréteur seulement quand la carte mémoire a changé (compteur de
   génération de `GuestMemory`), réveil d'un cœur inactif seulement si du travail l'attend, compteurs de profil
   par cœur (alignés sur une ligne de cache) au lieu de compteurs atomiques partagés, réveil de futex sans
   allocation.

### Essayé puis retiré (mesure défavorable)

- **Attente active avant de bloquer sur le verrou noyau** (`try_lock` répété 256 fois) : `threads` sur
  4 cœurs, médiane sur 15 exécutions 0,0303 s avec, 0,0260 s sans. L'attente active prend du temps de
  processeur aux threads invités sur un hôte à 4 threads.

### Mesures (interpréteur seul, médianes de 5)

| `parallel` | 1 cœur | 2 cœurs | 3 cœurs | 4 cœurs |
|---|---|---|---|---|
| synchronisé (v0.5, `--lockstep`) | 0,410 s | 0,209 s | 0,164 s | 0,116 s |
| cœurs libres (v0.6) | 0,410 s | 0,209 s | 0,138 s | **0,104 s (×3,9)** |

| `threads` (une même série de mesures) | 1 cœur | 2 cœurs | 4 cœurs |
|---|---|---|---|
| synchronisé (v0.5, `--lockstep`) | 0,0083 s | 0,0188 s | 0,0224 s |
| cœurs libres (v0.6) | 0,0083 s | 0,0230 s | 0,0266 s |
| **référence : même algorithme compilé nativement** (pthreads, futex Linux, `taskset` sur 1, 2, 4 processeurs ; médiane de 5) | 0,0015 s | 0,0038 s | 0,0072 s |

Lecture honnête : `threads` est un programme de contention pure. Sur le **vrai processeur**, il est déjà
environ 5 fois plus lent sur 4 cœurs que sur 1. Le mode à cœurs libres reproduit ce comportement (×3,2) : les
threads s'exécutent réellement en même temps et se disputent le mutex (≈ 10 000 à 36 000 appels futex). Le
mode synchronisé est plus rapide sur ce programme parce que ses tours sérialisent grossièrement les threads
(240 appels futex seulement), pas parce que ses appels coûtent moins cher. Choix : **cœurs libres par
défaut** (gain sur le calcul parallèle, comportement fidèle au matériel) ; `--lockstep` ou moins de cœurs
pour un programme dominé par la contention, comme sur une vraie machine.

## 3. Recompilation dynamique des blocs (`src/x86/X86Jit`)

### Principe

L'invité et l'hôte sont tous deux x86-64 : un bloc de base est traduit en **ré-encodant** ses instructions
pour l'hôte (encodeur Zydis).

- Les registres généraux invités vivent dans les registres hôtes de même numéro pendant l'exécution du code
  traduit, sauf RSP (l'hôte garde sa pile ; RSP invité est dans le contexte). Les drapeaux invités sont les
  drapeaux de l'hôte.
- Tout accès mémoire invité passe par une **TLB logicielle par cœur**, intégrée au code traduit (page
  invitée → page hôte, tables lecture et écriture, droits vérifiés au remplissage). Un défaut de TLB, un
  accès qui chevauche deux pages ou une instruction atomique mal alignée fait **sortir du code traduit à
  cette instruction** : l'interpréteur l'exécute (fautes précises, MMIO), puis la TLB est remplie.
- Sous-ensemble traduit (liste blanche) : `mov`, `movzx`, `movsx`, `movsxd`, `lea`, arithmétique et logique,
  `imul`/`mul`, décalages et rotations, `bt*`, `setcc`, `cmovcc`, `xchg`/`xadd`/`cmpxchg` (avec `lock`,
  réellement atomiques sur la mémoire hôte), `cbw`…`cqo`, `bswap`, `nop`, `push`, `pop`, `leave`, `call`,
  `ret`, `jmp`, `jcc`. Un bloc est traduit jusqu'à sa première autre instruction ; l'interpréteur exécute le
  reste. **Toujours interprétés** : division (`#DE`), `syscall`, instructions de chaîne, x87, SSE et AVX,
  registres 8 bits hauts, adressage 32 bits.
- Un bloc est traduit à sa 2ᵉ exécution. Les blocs sont **chaînés** : une sortie vers une adresse
  constante déjà traduite devient un saut direct. Chaque bloc commence par **déduire sa longueur du budget
  d'instructions** et sort s'il ne le couvre pas : les nombres d'instructions restent exacts à l'unité et le
  code traduit rend la main au plus tard à la fin du quantum.
- Drapeaux : les vérifications ajoutées (TLB, budget) sauvegardent les drapeaux invités (`pushfq`) et ne les
  restaurent (`popfq`) que s'ils sont encore lus plus loin (analyse de vivacité dans le bloc ; supposés lus
  après le bloc). Toute sortie restaure les drapeaux exacts.
- **W^X** : le code est écrit par une seconde vue de la même mémoire (mappage double : `memfd` sous Linux,
  section partagée sous Windows) ; la vue exécutable n'est jamais inscriptible. Le code n'est traduit qu'à
  partir de pages invitées non inscriptibles (comme le cache de blocs de l'interpréteur). Si le mappage double
  est impossible, repli sur des changements de protection (`mprotect`/`VirtualProtect`) ; ce repli a d'abord
  été le seul mode et coûtait cher en multi-cœur (voir ci-dessous).
- Carte mémoire modifiée (`unmap`, `protect`) : TLB et code traduit vidés. Cache de code plein (8 Mio par
  cœur) : tout est retraduit.

### Validation (comparée en permanence à l'interpréteur)

| Vérification | Résultat |
|---|---|
| Test différentiel contre le processeur hôte, chaque instruction traduite seule (`X86DifferentialTest.TranslatedInstructionsMatchTheHostCpu`) | 187 des 371 formes exécutées en code traduit (les autres : vectorielles, division... restent interprétées), 300 entrées aléatoires chacune : aucune divergence ; campagne longue (`PS5V_DIFF_ITERATIONS=5000`) : 974 884 exécutions en code traduit, aucune divergence |
| Programmes complets, code traduit contre interpréteur seul, mode séquentiel déterministe (`X86JitTest`) | 14 programmes × statique/PIE × {1 cœur, seuil 2 ; 4 cœurs, quantum 997, seuil 1} : sortie, fin, instructions par cœur et par thread, quanta, registres finaux, empreinte de toute la mémoire invitée **identiques** ; fautes précises identiques |
| `ps5v-cli x86run --jit-verify` sur les 28 binaires de test | 28 × IDENTIQUES |
| Contre-épreuves (défauts injectés volontairement, puis retirés) | condition de saut inversée : détectée par les programmes et le test différentiel ; décompte d'instructions faussé d'une unité : détecté par la comparaison des compteurs ; drapeaux non restaurés après la TLB : **non détecté par les programmes** (le code compilé ne garde jamais de drapeaux vivants à travers un accès mémoire traduit), détecté par le test différentiel |
| Cœurs libres avec code traduit (`threads`, `tls`, `syscalls`, `parallel`, `heap` ; 2, 3, 4, 8 cœurs ; quanta 5 à 20 000) | 960 exécutions, 0 écart de sortie |
| Repli sans mappage double (`PS5V_JIT_SINGLE_MAPPING=1`) | mêmes tests, tous réussis |

### Mesures (médianes de 5, Release)

| Programme | Interpréteur seul | Code traduit | Gain | Natif |
|---|---|---|---|---|
| `benchmark` (1 cœur) | 0,493 s | **0,032 s** | **×15** | 0,0075 s (le code traduit est 4,3 fois plus lent) |
| `parallel`, 1 cœur | 0,388 s | **0,0084 s** | **×46** | — (threads non pris en charge en natif) |
| `parallel`, 2 cœurs | 0,196 s | 0,0051 s | ×38 | — |
| `parallel`, 4 cœurs | 0,104 s | 0,0054 s | ×19 | — |
| `threads`, 1 cœur | 0,0081 s | 0,0066 s | ×1,2 | 0,0014 s |
| `threads`, 4 cœurs | 0,0275 s | 0,0227 s | ×1,2 | 0,0060 s |
| `heap` (1 cœur) | 0,0074 s | 0,0071 s | ×1,04 | — |

Instructions hôte par instruction invitée (callgrind, tout le processus) :

| Programme | Interpréteur seul | Code traduit |
|---|---|---|
| `benchmark` | 143,5 | **8,0** |
| `parallel` | 131,3 | **1,5** |
| `threads` | 183,6 | 28,7 |

Lecture :

- Les programmes de calcul gagnent un ordre de grandeur ou plus. `parallel` traduit fait ≈ 6,5 milliards
  d'instructions invitées par seconde sur un cœur : sa boucle ne fait que des opérations sur registres,
  recopiées telles quelles.
- **Au-delà de 2 cœurs, `parallel` traduit ne va plus plus vite** : le programme ne dure plus que 5 ms et
  les coûts fixes dominent (création des 8 threads avec arrêt de tous les cœurs, traduction des mêmes
  blocs une fois par cœur, chargement).
- Le **mappage double** a été ajouté après mesure : avec des changements de protection, traduire 44 blocs
  sur 4 cœurs prenait 5 à 9 ms au total (chaque `mprotect` arrête tous les cœurs du processus pour vider leur
  TLB), contre 0,5 ms avec le mappage double.
- `threads` et `heap` gagnent peu : le premier est dominé par la synchronisation, le second par le premier
  accès à chaque page (≈ 4 300 sorties sur défaut de TLB pour 17 Mio touchés une fois).
- `simd` n'est pas accéléré (code vectoriel, toujours interprété).

### Décision

Le gain mesuré justifie l'adoption : la recompilation est **active par défaut** (`SystemConfig::jit`,
`ps5v-cli x86run`, page Analyse x86-64) quand l'hôte est un x86-64 ; `--no-jit` (ou la case à cocher)
donne l'interpréteur seul, et `--jit-verify` compare les deux sur n'importe quel programme de test. Elle
reste marquée **expérimentale** : validée sur les programmes et les formes d'instructions du projet
seulement, et sous Linux seulement (le chemin Windows est compilé, pas exécuté).

## Limites connues

- Pas de traduction des instructions vectorielles (SSE/AVX), de la division ni des chaînes.
- Les retours (`ret`) et sauts indirects repassent par la boucle de l'interpréteur (pas encore de cache de
  cibles indirectes dans le code traduit).
- Un cache de code par cœur : un même bloc est traduit une fois par cœur qui l'exécute.
- Le contrôle d'interruption (arrêt de tous les cœurs) n'a lieu qu'à la sortie du code traduit, donc au plus
  un quantum (20 000 instructions par défaut) plus tard.
