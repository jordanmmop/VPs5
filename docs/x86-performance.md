# Performances de l'exécution x86-64 (v0.6, v0.7)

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

## 3. Recompilation dynamique des blocs (`src/x86/X86Jit`, v0.6)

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

## 4. Étendre le code traduit (v0.7)

### Programmes de test plus longs

Deux programmes ont été ajoutés pour mesurer ce que `simd` (16 instructions vectorielles) et `fibonacci`
(quelques centaines d'instructions) ne pouvaient pas montrer. Leurs sorties attendues sont calculées
**indépendamment** par `scripts/x86-test-outputs.py` (arithmétique entière exacte en Python ; les valeurs
sont choisies pour que chaque calcul flottant soit exact), et l'exécution native du même binaire sur le
processeur hôte donne la même sortie.

| Programme | Contenu | Instructions |
|---|---|---|
| `vector` | produits de matrices 64×64 en `float` (`vbroadcastss` + `vfmadd231ps`), produit scalaire en `double`, générateur xorshift sur 8 voies de 32 bits, divisions vectorielles tronquées | 11,0 M (statique), 12,4 M (PIE) |
| `calls` | `fib(24)` récursif, 90 000 PGCD (`div`), exponentiation modulaire, divisions signées 64 et 32 bits (`idiv`), tri rapide avec comparateur par pointeur de fonction, machine à pile (`switch` → table de sauts), appels par table de fonctions | 18,8 M |

Clang a émis pour `vector.c` 8 instructions absentes de l'interpréteur ; elles ont été ajoutées, chacune
avec des cas du test différentiel contre le processeur hôte (26 cas, tous identiques du premier coup) :
`vpmuludq`, `vpermq`, `vpblendd`, `vpcmpgtq`, `vblendvps`, `vcvtdq2pd`, `vpackssdw`, `vpextrd`
(230 mnémoniques au total).

### Ce qui est maintenant traduit

- **Vectoriel (VEX : AVX, AVX2, FMA)** : exactement le sous-ensemble vectoriel de l'interpréteur (une
  instruction qu'il refuse doit arrêter le programme, traduite ou non). Les registres `ymm` invités vivent
  dans les `ymm` hôtes de même numéro pendant le code traduit (chargés et rangés par les trampolines) ; MXCSR
  vaut la valeur par défaut, avec laquelle l'interpréteur calcule ; sous Windows, `xmm6`–`xmm15` de l'hôte
  sont sauvegardés (registres préservés de l'ABI). Les déplacements alignés (`vmovaps`, `vmovapd`,
  `vmovdqa`) vérifient l'alignement et laissent l'interpréteur lever le `#GP` précis. Seulement si l'hôte
  a AVX, AVX2 et FMA et si le système sauvegarde les `ymm` (CPUID, XGETBV).
- **BMI1, BMI2, `popcnt`, `lzcnt`** (`andn`, `mulx`, `shlx`, `shrx`, `sarx`, `rorx`, `tzcnt`...) : seulement
  si l'hôte a l'extension correspondante (sans BMI1, `tzcnt` s'exécuterait comme `bsf`, avec un autre
  résultat).
- **Division** (`div`, `idiv` 16, 32 et 64 bits) : les cas qui provoquent `#DE` sont laissés à
  l'interpréteur, qui lève la faute précise : diviseur nul, quotient non signé trop grand, et pour `idiv` un
  dividende qui n'est pas l'extension de signe de RAX ou un diviseur −1 (avec un dividende étendu, seuls cas
  de dépassement). Les drapeaux, indéfinis après une division sur le processeur, sont conservés comme le
  fait l'interpréteur (`pushfq`/`popfq` autour de la division).
- **Retours et branchements indirects** (`ret`, `jmp`/`call` par registre ou mémoire) : une table de 1 024
  cibles (adresse invitée → entrée du bloc traduit) est consultée par le code traduit ; si la cible est
  connue, saut direct (l'entrée du bloc décompte son budget), sinon sortie vers la boucle de l'interpréteur,
  qui complète la table.

Couverture du test différentiel à travers le code traduit : **385 formes sur 397** (contre 187 sur 371 en
v0.6) ; les 12 restantes sont les 8 formes qui utilisent `ah`, `bh`, `ch` ou `dh` et `pause`, `mfence`,
`lfence`, `sfence`, laissées à l'interpréteur (comme `syscall`, `hlt`, `int3`, `ud2`, `jrcxz`, les divisions
8 bits et les chaînes, absents du test différentiel). Campagne longue : 1 964 843 exécutions en code
traduit, aucune divergence.

### Défaut trouvé par les nouveaux programmes

Avec chaque bloc traduit à sa première exécution et de petits quanta, `vector-pie` affichait
`-2\xEF7992` au lieu de `-207992`, alors que la mémoire et les registres finaux étaient identiques. Une
comparaison pas à pas (interpréteur seul contre code traduit, après chaque quantum) a isolé le bloc
`sub r8d, edi ; or r8b, 0x30 ; mov byte ptr [rsp + rax - 1], r8b ; ...` : `r8` était choisi comme registre
de travail pour traduire l'adresse alors que l'instruction range `r8b`. Cause : la numérotation des
registres utilisait `ZydisRegisterGetId`, qui pour les registres 8 bits donne leur rang parmi
`AL…BH, SPL…DIL, R8B…` (R8B → 12), pas le numéro matériel. Le défaut existait en v0.6 ; aucun programme
ne l'avait déclenché. Corrigé (registre 64 bits englobant), et un test de non-régression
(`X86JitTest.ByteRegistersKeepTheirHardwareNumber`) échoue avec l'ancien code et réussit avec le nouveau.

### Validation

| Vérification | Résultat |
|---|---|
| `X86JitTest` : 16 programmes × statique/PIE × {1 cœur, seuil 2 ; 4 cœurs, quantum 997, seuil 1}, code traduit contre interpréteur seul | identiques (sortie, fin, instructions, quanta, registres, mémoire) |
| `x86run --jit-verify --cores 4 --quantum 997` avec seuil 1 et 2, sur les 32 binaires | 64 × IDENTIQUES |
| Divisions traduites contre interpréteur, y compris toutes les fautes `#DE` et les chemins lents (`X86JitTest.TranslatedDivisions…`) | identiques ; contre-épreuve : sans restauration des drapeaux après `div`, le test échoue |
| Comparaison pas à pas (après chaque quantum de 997, 500, 101 et 37 instructions) sur `vector-pie` | identique après correction |
| Exécutions parallèles répétées (`threads`, `tls`, `syscalls`, `parallel`, `heap` ; 2 à 8 cœurs) | 240, aucun écart |

### Mesures (médianes de 5, Release, secondes)

| Programme | Interpréteur seul | Code traduit v0.6 | Code traduit v0.7 | Natif |
|---|---|---|---|---|
| `benchmark` | 0,490 | 0,0318 | **0,0169** (×29) | 0,0074 |
| `calls` | 0,243 | 0,243 (aucun gain) | **0,0574** (×4,2) | 0,0081 |
| `vector` | 0,211 | — (instructions absentes) | **0,0100** (×21) | 0,0015 |
| `parallel`, 4 cœurs | 0,106 | 0,0055 | 0,0047 | — |
| `threads`, 4 cœurs | 0,021 | 0,018 | 0,019 | — |

Les mesures v0.6 sont celles d'une compilation de la v0.6 (commit `3fc5c21`) sur les mêmes binaires. Sans
traduction du vectoriel (`PS5V_JIT_NO_VECTOR=1`, diagnostic), `vector` prend 0,187 s et `benchmark`
0,034 s.

Instructions hôte par instruction invitée (callgrind, tout le processus) : `benchmark` 3,1 (8,0 en v0.6),
`calls` 8,6, `vector` 9,8. Dans `calls`, 89 % de ces instructions sont dans le code traduit lui-même :
l'écart restant au natif (×7) vient surtout des accès mémoire (registres de travail sauvegardés, contrôle
de TLB, drapeaux autour du contrôle) sur chaque `push`, `pop`, `call` et `ret`. Dans `vector`, la traduction
pèse 13 % du temps (≈ 12 µs par bloc ; 106 blocs pour un programme de 10 ms).

### Cache de code partagé entre les cœurs : mesuré, non retenu

| Programme | Cœurs | Temps | Blocs traduits (tous cœurs) | Temps de traduction (somme des cœurs) |
|---|---|---|---|---|
| `parallel` | 1 / 2 / 4 | 8,3 / 5,2 / 5,7 ms | 12 / 23 / 39 | 0,1 / 0,3 / 0,4 ms |
| `threads` | 1 / 2 / 4 | 6,1 / 20,6 / 22,6 ms | 28 / 57 / 95 | 0,4 / 0,9 / 1,4 ms |
| `calls`, `vector`, `heap`, `tls` (un seul thread actif) | 1 / 2 / 4 | inchangé | inchangé | inchangé (aucune duplication) |

Un cache partagé économiserait au plus la traduction dupliquée : 0,3 à 1 ms de temps processeur par
exécution, répartis sur des cœurs qui travaillent en parallèle, soit ≈ 4 à 6 % du temps des cœurs sur des
programmes de 5 à 20 ms, et rien sur les programmes à un thread. En face, le code traduit adresse le
contexte de **son** cœur (TLB, budget, RSP invité, registres sauvegardés) par adressage relatif à RIP ; le
partager demanderait de dédier un registre hôte à ce contexte (un de moins pour les registres invités, un
surcoût sur chaque accès mémoire) et de synchroniser traduction et chaînage entre cœurs. **La mesure ne le
justifie pas** ; à réévaluer avec des programmes beaucoup plus grands (milliers de blocs exécutés par
plusieurs threads).

## Limites connues

- Pas de traduction des instructions de chaîne, de x87 ni de SSE non VEX (également absentes de
  l'interpréteur) ; `syscall`, `pause`, les barrières, `jrcxz`, les registres `ah`–`dh` et les divisions
  8 bits restent interprétés.
- Chaque accès mémoire traduit coûte une quinzaine d'instructions hôte (contrôle de TLB) plus la sauvegarde
  de registres de travail : c'est l'essentiel de l'écart au natif sur du code riche en appels.
- Un cache de code par cœur (mesuré ci-dessus) ; traduction ≈ 12 µs par bloc.
- Le contrôle d'interruption (arrêt de tous les cœurs) n'a lieu qu'à la sortie du code traduit, donc au plus
  un quantum (20 000 instructions par défaut) plus tard.
- Validé sous Linux seulement ; sous Windows (sauvegarde de `xmm6`–`xmm15`, mappage double), compilé
  uniquement.
