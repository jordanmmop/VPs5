# Couche système x86-64 minimale et threads multi-cœurs (v0.5, cœurs libres en v0.6)

L'étape 0.5 donne aux programmes x86-64 de test du projet un environnement plus proche de ce qu'attend un
vrai programme :
- de la mémoire dynamique, une horloge et du stockage local aux threads ;
- des threads répartis sur plusieurs cœurs invités, avec des instructions atomiques réellement atomiques ;
- de nouvelles instructions ajoutées **uniquement** quand du code compilé les exigeait, chacune validée par
  le test différentiel.

**Ce que ce n'est pas** : l'environnement système de la PS5. L'ABI v2 est une convention **inventée pour le
projet**. Aucun logiciel PS5 n'est exécuté ni pris en charge.

## 1. ABI de test v2 (`src/x86/X86System.h`, `tests/x86/src/ps5v_system.h`)

`syscall`, numéro dans `rax`, arguments dans `rdi`, `rsi`, `rdx`, résultat dans `rax`. Une valeur négative
est un code d'erreur, avec la numérotation Linux par commodité : −3 thread inexistant, −11 réessayer,
−12 mémoire insuffisante, −14 adresse invalide, −22 argument invalide, −35 interblocage.

| N° | Appel | Traitement | Notes |
|---|---|---|---|
| 0 | `exit(code)` | différé | termine **tout** le processus |
| 1, 2 | `putchar(c)`, `puts(s)` | immédiat | console partagée, sous verrou (un `puts` n'est jamais coupé) |
| 3 | `map(taille, droits)` → adresse | différé | droits : 1 lecture, 2 écriture, 4 exécution ; zone `0x1000_0000_0000` ; budget 1 Gio ; page de garde après chaque région |
| 4 | `unmap(adresse, taille)` | différé | région entière obtenue par `map` ; la plage est réutilisable |
| 5 | `protect(adresse, taille, droits)` | différé | pages d'une région de `map` ; vide les caches de code |
| 6 | `clock()` → ns | immédiat | horloge monotone depuis le début du processus (temps hôte réel) |
| 7 | `set_fs_base(adresse)` | immédiat | registre de TLS du thread appelant |
| 8 | `thread_create(entrée, a0, a1)` → id | différé | pile de 256 Kio + page de garde ; `rdi = a0`, `rsi = a1` ; TLS initialisé |
| 9 | `thread_exit(code)` | différé | libère la pile et le TLS ; réveille les threads en attente |
| 10 | `thread_join(id)` → code | différé | bloque jusqu'à la fin du thread |
| 11 | `futex_wait(adresse, attendu)` | différé | dort si le mot de 32 bits vaut `attendu` (sinon −11) |
| 12 | `futex_wake(adresse, n)` → nombre | différé | réveille au plus `n` threads, dans l'ordre d'attente |
| 13 | `yield()` | différé | fin de quantum, le thread repasse en fin de file |
| 14, 15 | `thread_id()`, `core_count()` | immédiat | |
| 16 | `gpu_submit(adresse, octets)` (ABI v3, v0.8) | immédiat, soumissions sérialisées | tampon de commandes graphiques ; voir [gpu-commands.md](gpu-commands.md) |

**Stockage local aux threads.** Si l'ELF a un segment `PT_TLS` (variables `__thread`), la couche système
prépare pour chaque thread un bloc TLS, comme le ferait un chargeur de programmes. Elle copie `.tdata`, met
`.tbss` à zéro et applique la variante II de x86-64 : la base FS pointe sur le *thread pointer*, et `fs:0`
contient sa propre adresse.

## 2. Exécution multi-cœur (`src/x86/X86System.cpp`)

```
         coordinateur (thread appelant)                     cœurs invités (threads hôtes)
  ┌───────────────────────────────────────┐   tour   ┌──────────────┬──────────────┬─────┐
  │ ordonnancement : threads → cœurs      │ ───────► │ X86Interpreter│ X86Interpreter│ ... │
  │ appels différés : threads, futex, map │ ◄─────── │ (quantum)     │ (quantum)     │     │
  │ fin, fautes, interblocage, budget     │ barrière └──────────────┴──────────────┴─────┘
  └───────────────────────────────────────┘          mémoire invitée partagée (GuestMemory)
```

- **Réutilisation de la v0.2** : le moteur des quanta de la machine PVX-1 (threads hôtes dédiés et barrière
  à attente active `SpinBarrier`) est extrait en un composant générique, `emu::QuantumRunner`. La machine
  PVX-1 l'utilise toujours (ses tests SMP sont inchangés), et la couche système x86-64 l'utilise à son tour.
- **Cœurs** : chaque cœur est un `X86Interpreter` avec son propre cache de blocs ; la mémoire invitée est
  partagée. Le mode parallèle utilise un thread hôte par cœur. Le mode séquentiel exécute les cœurs à tour
  de rôle sur un seul thread, de façon **déterministe** : même nombre d'instructions par cœur, même nombre
  de tours et même entrelacement d'une exécution à l'autre (cela est testé).
- **Appels différés** : un appel qui modifie un état partagé (threads, futex, mappings, fin) met le cœur
  en pause. Le coordinateur le traite entre deux tours, quand **tous** les cœurs sont arrêtés. Aucun
  verrou n'est donc nécessaire dans le « noyau », et un `futex_wait` ne peut pas manquer un réveil : la
  valeur est relue au moment du traitement.
- **Ordonnancement** : chaque cœur exécute au plus un quantum (20 000 instructions par défaut, option
  `--quantum`). S'il y a plus de threads prêts que de cœurs, ils tournent en tourniquet à chaque quantum.
  Un thread bloqué (join, futex) libère son cœur.
- **Interblocage** : si aucun thread ne peut progresser alors qu'il en reste, le processus s'arrête avec un
  message qui dit qui attend quoi, par exemple :
  `interblocage : aucun thread ne peut progresser ; le thread 1 attend la fin du thread 2 ; le thread 2 attend le futex 0x2023E8`.
- **Fautes** : une faute dans n'importe quel thread arrête le processus. Le message nomme le thread
  (`thread 2 : faute memoire : ecriture de 8 octet(s) a 0x00000020 ...`).
- **Budget d'instructions** : il est partagé entre les cœurs actifs et n'est jamais dépassé, y compris en
  multi-cœur.

### Cœurs libres (v0.6, mode parallèle par défaut)

Le schéma ci-dessus (tours séparés par des barrières) est celui de la v0.5, conservé sous `--lockstep` et
pour le mode séquentiel. Depuis la v0.6, le mode parallèle laisse chaque cœur tourner **sans barrière** :

- un appel de synchronisation (`futex_wait`, `futex_wake`, `thread_join`, `thread_exit`, `yield`, `exit`) est
  traité aussitôt par le cœur appelant, sous un verrou « noyau » ; s'il bloque le thread, le cœur prend un
  autre thread prêt. Un `futex_wait` ne peut toujours pas manquer un réveil : la valeur est relue sous le
  verrou, et le réveil prend le même verrou ;
- `futex_wake`, `futex_wait` dont le mot a déjà une autre valeur et `yield` sans autre thread prêt sont
  servis pendant l'appel lui-même, sans sortir de l'interpréteur ;
- seuls `map`, `unmap`, `protect` et la création de thread **arrêtent tous les cœurs** (au bloc de base
  suivant, ou à la sortie du code traduit) : la carte mémoire n'est jamais modifiée pendant qu'un cœur
  traduit une adresse ;
- le budget d'instructions est réservé par quantum dans un compteur atomique partagé, et n'est jamais dépassé ;
- l'interblocage est détecté quand aucun cœur n'a de thread et qu'aucun thread n'est prêt.

Mesures, comparaison avec le mode synchronisé et avec le même algorithme exécuté nativement :
[x86-performance.md](x86-performance.md).

### Instructions atomiques

Le préfixe `lock` (sur `add`, `adc`, `sub`, `sbb`, `and`, `or`, `xor`, `inc`, `dec`, `neg`, `not`, `xadd`
et `cmpxchg`) et `xchg` avec un opérande mémoire sont exécutés avec `std::atomic_ref` sur la RAM invitée.
Ils sont donc **réellement atomiques** entre les threads hôtes. `cmpxchg` utilise `compare_exchange_strong` ;
depuis la v0.6, `add`, `sub`, `and`, `or`, `xor`, `inc`, `dec`, `xadd` et `xchg` font une seule opération
atomique matérielle (`fetch_add`, `fetch_and`, `exchange`...), `adc`, `sbb`, `neg` et `not` une boucle de
compare-and-swap. Le code traduit (v0.6) exécute ces instructions telles quelles sur la mémoire hôte. `mfence`, `lfence` et `sfence` posent une barrière complète.
Un accès verrouillé non aligné (« split lock ») est refusé explicitement.

## 3. Instructions ajoutées parce que du code compilé les exigeait

Méthode : compiler les programmes de test, les exécuter, puis ajouter seulement les instructions signalées
« non prises en charge ». Chaque ajout est validé par le test différentiel contre le processeur hôte avant
d'être conservé.

| Instruction | Exigée par | Usage par Clang |
|---|---|---|
| `vpunpcklqdq` | `heap.c` | assemblage de vecteurs d'indices de boucle |
| `vpcmpeqd` | `heap.c` | création d'un registre « tout à un » |
| `vpcmpeqq` | `heap.c` | comptage vectorisé de mots non nuls |
| `lock inc`, `lock dec`, `lock cmpxchg`, `xchg` mémoire | `threads.c`, mutex à futex | `__atomic_fetch_add` (résultat inutilisé), `__atomic_compare_exchange`, `__atomic_exchange` |

`xadd`, les autres formes verrouillées et les barrières font partie des instructions atomiques demandées pour
l'étape ; elles sont validées de la même façon. Le sous-ensemble passe ainsi de 214 à **222 mnémoniques**.

## 4. Programmes de test (`tests/x86/src`, compilés avec Clang 18)

| Programme | Vérifie | Sortie attendue (extrait) |
|---|---|---|
| `heap` | `map`, `unmap`, `protect`, `clock`, erreurs | `somme des pages : 4310646276`, codes −22 / −12 |
| `tls` | `__thread` (`.tdata` et `.tbss`), 4 threads, `yield` | chaque thread garde sa copie : 1005, 1105, 1205, 1305 |
| `threads` | 8 threads : `lock inc`, mutex à futex, `cmpxchg`, sommes partielles | `compteur atomique : 160000`, `compteur sous mutex : 40000` |
| `parallel` | 8 threads de calcul (mesure) | `total : 33554924768725` (recalculé indépendamment en Python) |
| `syscalls` | chaque chemin d'erreur de l'ABI ; appel inconnu → faute | `join de soi-meme : 35`, `futex_wait non aligne : 14`… |
| `deadlock` | interblocage volontaire | arrêt expliqué |
| `threadfault` | faute dans un thread secondaire | `thread 2 : faute memoire ...` |

## 5. Validation

| Vérification | Résultat |
|---|---|
| `heap`, `tls`, `threads`, `parallel` (statiques et PIE) sur 1 cœur séquentiel, 4 cœurs séquentiels, 2, 4 et 8 cœurs parallèles, quanta de 100 à 20 000 | sorties **exactes** partout |
| Campagne de 120 configurations (1 à 8 cœurs × parallèle / séquentiel × 3 quanta) | aucun écart |
| `threads` sur 4 cœurs parallèles avec un quantum de 100, répété 300 fois | aucun écart |
| **Contre-épreuve** : opérations `lock` rendues volontairement non atomiques | le mutex perd des déverrouillages, et l'interblocage est **détecté à chaque essai** ; les tests sont donc capables de voir une atomicité cassée |
| Test différentiel (371 formes, dont les atomiques) en campagne longue | 7 420 000 exécutions, aucune divergence |
| `heap` exécuté nativement (appels mémoire et horloge pris en charge par l'exécution native) | sortie identique à l'interpréteur (seule la réutilisation d'adresse, qui dépend de l'hôte, est exclue de la comparaison) |
| `QuantumRunner` : chaque cœur exécuté exactement une fois par tour, en parallèle comme en séquentiel | testé (2 000 tours) ; tests SMP de la machine PVX-1 inchangés ; `ps5v-cli bench` PVX-1 après extraction : ×2,43 sur 3 cœurs, ×3,0 sur 4 (×2,5 sur 3 en v0.2) |

## 6. Mesures (Release, conteneur de développement : Xeon 2,3 GHz, 4 threads logiques)

Mesures de la v0.5 (interpréteur seul, tours synchronisés). Celles de la v0.6 (cœurs libres, recompilation
dynamique) sont dans [x86-performance.md](x86-performance.md).

`ps5v-cli x86run tests/x86/bin/parallel-static.elf --cores N` (8 threads, 56 millions d'instructions),
médianes de 3 passes :

| Cœurs invités | Temps | Débit total | Accélération |
|---|---|---|---|
| 1 | 0,41 s | ≈ 137 MIPS | référence |
| 2 | 0,19 s | ≈ 290 MIPS | ×2,1 |
| 3 | 0,14 s | ≈ 400 MIPS | ×2,9 |
| 4 | 0,14 s | ≈ 400 MIPS | ×2,9 (l'hôte n'a que 4 threads logiques, partagés avec le système) |
| 4, séquentiel | 0,37 s | ≈ 150 MIPS | ×1,1 (un seul thread hôte) |
| 8 | 0,21 à 0,28 s | ≈ 200 à 270 MIPS | plus lent : plus de cœurs invités que de threads hôtes |

**Cas défavorable** : `threads` (≈ 880 000 instructions, dominé par la synchronisation) prend 0,0075 s sur
1 cœur et ≈ 0,021 s sur 4 cœurs parallèles, soit **environ 2,6 fois plus lent**. Chaque appel futex
interrompt le quantum du cœur appelant, et les variables partagées sont très disputées. Le parallélisme ne
sert donc qu'aux charges de calcul. Recommandation : ne pas configurer plus de cœurs invités que de threads
hôtes.

## 7. Utilisation

```bash
ps5v-cli x86run tests/x86/bin/threads-pie.elf --cores 4            # 4 cœurs, threads hôtes dédiés
ps5v-cli x86run tests/x86/bin/threads-pie.elf --cores 4 --sequential --quantum 997   # déterministe
ps5v-cli x86run tests/x86/bin/parallel-static.elf --cores 3 --quiet  # mesure
ps5v-cli x86run tests/x86/bin/heap-static.elf --compare            # interpréteur puis natif
ps5v-cli x86run tests/x86/bin/threads-pie.elf --cores 4 --lockstep --profile   # tours v0.5, profil
ps5v-cli x86run tests/x86/bin/parallel-pie.elf --cores 4 --no-jit  # interpréteur seul (pas de code traduit)
```

`--profile` affiche où va le temps : quanta, appels traités sur le cœur ou entre deux tours, temps
d'exécution et d'attente des cœurs, arrêts globaux, appels par type.

Dans l'interface, la page **Analyse x86-64** propose un choix *Cœurs* (1 à 8) et une case
*Recompilation dynamique* à côté de *Exécuter*.

## 8. Limites

- L'exécution native (référence) ne prend en charge que la partie mono-thread de l'ABI v2. Threads, futex
  et TLS y sont **refusés explicitement** : il faudrait changer le registre FS de l'hôte, ce qui est
  impossible sous Windows et casserait le TLS de l'hôte sous Linux.
- Le modèle mémoire x86 (TSO) n'est garanti que sur un hôte x86-64, la cible du projet. Les accès non
  verrouillés concurrents sont exécutés tels quels, comme sur le matériel.
- `clock()` donne le temps hôte réel : les programmes ne doivent pas en faire dépendre leur sortie.
- Ni signaux, ni fichiers, ni réseau, ni processus multiples ; au plus 64 threads et 8 cœurs.
