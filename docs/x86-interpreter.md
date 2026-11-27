# Interpréteur x86-64 et exécution native comparée (v0.4.0)

> Suite (v0.5) : couche système, threads multi-cœurs, instructions atomiques et 8 instructions de plus
> (222 mnémoniques) — voir [x86-system.md](x86-system.md). v0.6 / v0.7 : recompilation dynamique et
> 8 instructions vectorielles de plus exigées par le programme `vector` (230 mnémoniques au total) — voir
> [x86-performance.md](x86-performance.md).

**Critère de réussite de l'étape 0.4 : atteint.** Les 8 programmes de test x86-64 (4 programmes, chacun en
version à adresses fixes et en version PIE) s'exécutent dans l'interpréteur et affichent exactement leur
sortie attendue, avec le bon code de sortie. Il en va de même pour le programme de mesure `benchmark`
(~60 millions d'instructions).

Ce que cela **n'est pas** : l'émulation du processeur de la PS5 ni l'exécution d'un logiciel PS5. Les
programmes utilisent une ABI de test inventée pour le projet, et l'interpréteur ne couvre qu'un
sous-ensemble défini du jeu d'instructions.

## 1. Fonctionnement (`src/x86/X86Interpreter`)

1. **Décodage** par Zydis, le décodeur déjà validé contre `llvm-objdump`. Chaque instruction est convertie
   en une forme compacte : opérandes registre, mémoire, immédiat ; adresses relatives à `rip` résolues ;
   code de condition.
2. **Blocs de base mis en cache**, jusqu'au prochain saut ou appel. Seul le code situé sur des pages **non
   inscriptibles** est mis en cache : du code auto-modifiant sur une page RWX est donc toujours redécodé
   (cela est testé). Les blocs sont **chaînés** : une boucle ne repasse pas par la table de hachage.
3. **Exécution** : registres 64 bits, `rflags` calculés exactement (CF, PF, AF, ZF, SF, OF), 16 registres
   `ymm` de 256 bits avec la sémantique VEX (mise à zéro des bits hauts). La mémoire invitée est celle de la
   v0.3 (47 bits, droits R/W/X), avec un petit TLB logiciel.
4. **Fautes précises** : en cas de faute, `rip` désigne l'instruction fautive et aucun registre n'a été
   modifié par elle. C'est vérifié pour les accès mémoire invalides, l'écriture dans le code, `#DE`,
   `#UD`, `int3`, `hlt` et les accès vectoriels alignés mal alignés.
5. **`syscall` intercepté** : `rcx` et `r11` sont positionnés comme par le processeur, puis l'appel est
   transmis à l'hôte. Les programmes du projet utilisent l'**ABI de test** (`rax` = 0 exit, 1 putchar,
   2 puts). Tout autre numéro arrête le programme avec un message explicite.
6. **Aucune approximation** : une instruction valide hors du sous-ensemble arrête le programme avec le
   statut « instruction non prise en charge ». Le message donne l'adresse, le texte désassemblé, les
   octets et la raison, par exemple :
   `instruction non prise en charge par l'interpreteur (instruction hors du sous-ensemble implemente) - a 0x201400 : vpmulhuw xmm8, xmm0, xmm1 [c5 79 e4 c1]`.

### Sous-ensemble implémenté : 214 mnémoniques

| Famille | Instructions |
|---|---|
| Mouvements | `mov` (dont `movabs`), `movzx`, `movsx`, `movsxd`, `lea`, `push`, `pop`, `xchg`, `cbw`, `cwde`, `cdqe`, `cwd`, `cdq`, `cqo` |
| Arithmétique et logique | `add`, `adc`, `sub`, `sbb`, `cmp`, `and`, `or`, `xor`, `test`, `inc`, `dec`, `neg`, `not` |
| Décalages | `shl`, `shr`, `sar`, `rol`, `ror` |
| Multiplication et division | `imul` (formes à 1, 2 et 3 opérandes), `mul`, `div`, `idiv` (128 bits) |
| BMI1 / BMI2 / comptage | `mulx`, `shlx`, `shrx`, `sarx`, `rorx`, `andn`, `popcnt`, `lzcnt`, `tzcnt` |
| Contrôle | `jmp`, `call`, `ret` (`ret imm16` compris), `leave`, `jrcxz`, les 16 `jcc`, les 16 `setcc`, les 16 `cmovcc` |
| Système | `syscall` (intercepté), `nop` (toutes formes), `endbr64`, `pause` ; `int3`, `ud2`, `hlt` → faute |
| AVX : mouvements | `vmovaps`, `vmovapd`, `vmovdqa` (alignement vérifié), `vmovups`, `vmovupd`, `vmovdqu`, `vmovss`, `vmovsd`, `vmovd`, `vmovq`, `vzeroupper`, `vzeroall` |
| AVX / AVX2 : entiers | `vpadd{b,w,d,q}`, `vpsub{b,w,d,q}`, `vpmullw`, `vpmulhw`, `vpmulhuw`, `vpmulld`, `vpsll{w,d,q}`, `vpsrl{w,d,q}`, `vpsra{w,d}` (immédiat ou registre), `vpmovzx*`, `vpmovsx*` (12 formes), `vpand`, `vpandn`, `vpor`, `vpxor` |
| AVX : flottants | `vadd`, `vsub`, `vmul`, `vdiv` en `ps`, `pd`, `ss` et `sd` ; `vand`, `vandn`, `vor`, `vxor` en `ps` et `pd` ; `vucomiss`, `vucomisd`, `vcomiss`, `vcomisd` |
| FMA | `vfmadd{132,213,231}` en `ps`, `pd`, `ss` et `sd` (un seul arrondi, via `std::fma`) |
| Permutations | `vbroadcastss`, `vbroadcastsd`, `vpbroadcast{b,w,d,q}`, `vshufps`, `vshufpd`, `vpshufd`, `vmovshdup`, `vmovsldup`, `vextractf128`, `vextracti128`, `vinsertf128`, `vinserti128` |
| Conversions | `vcvttss2si`, `vcvttsd2si`, `vcvtsi2ss`, `vcvtsi2sd`, `vcvtdq2ps`, `vcvttps2dq` |

**Refusé explicitement** (exemples) : x87, SSE sans encodage VEX, AVX-512 (EVEX), instructions de chaînes
(`rep stos`…), accès via FS/GS (TLS), `cpuid`, `rdtsc`, `lock cmpxchg`, sauts lointains, adressage VSIB
(gather), modes autres que 64 bits.

## 2. Validation

| Vérification | Résultat |
|---|---|
| 8 programmes de test + `benchmark` (statique et PIE) dans l'interpréteur | sorties et codes de sortie **exacts** |
| Les mêmes programmes exécutés nativement sur le processeur hôte | sorties **identiques** à l'interpréteur |
| Résultats entiers du benchmark recalculés en C++ par le test | 78 498 nombres premiers ≤ 10⁶ ; hachage 6 441 201 370 623 168 |
| **Test différentiel** : 333 formes d'instructions, chacune exécutée par l'interpréteur et par le processeur hôte avec 300 jeux d'entrées aléatoires (valeurs limites incluses) ; registres, drapeaux définis, `ymm0`–`ymm3` et mémoire comparés | **identiques** (99 900 exécutions à chaque passage de la suite) |
| Campagne longue (`PS5V_DIFF_ITERATIONS=20000`) | **6 660 000 exécutions, aucune divergence** |
| Couverture : chacune des 214 mnémoniques est exercée par au moins un test | oui (différentiel, programmes ou tests unitaires) |
| Fautes (mémoire, `#DE`, `#UD`, alignement, saut vers des données) et instructions non prises en charge | statut, adresse et message vérifiés ; aucune mise à jour partielle |
| Programme `fault` (écriture à 0x10) | interpréteur et natif s'arrêtent sur **la même instruction** |
| Programme `spin` (boucle infinie) | arrêté par le budget d'instructions (interpréteur) ou par le délai (natif) |

Le test différentiel compare uniquement les drapeaux **définis** par l'architecture : par exemple, AF après
une opération logique et OF après un décalage de plus d'un bit sont indéfinis, donc ignorés. Les encodages
sont produits par `llvm-mc` (`scripts/gen-x86-diff-cases.py`), puis relus par Zydis pour vérification.

**Bugs trouvés par ces tests puis corrigés** :
- Un décalage ou une rotation 32 bits dont le compte masqué vaut 0 (`ror ebx, cl` avec `cl = 0x80`) doit
  quand même mettre à zéro les 32 bits hauts du registre. Le vrai processeur le fait, l'interpréteur ne le
  faisait pas.
- Avec la glibc renforcée (`_FORTIFY_SOURCE`, en Release), le retour depuis le gestionnaire de piège de
  l'exécution native était refusé. Le gestionnaire s'exécute désormais sur une pile de signal alternative.

**Non vérifié** : la propagation des NaN quand les **deux** opérandes sont des NaN (les entrées aléatoires
n'en produisent jamais deux à la fois), et le comportement hors du sous-ensemble (refusé).

## 3. Exécution native comparée (`src/x86/NativeRunner`)

But : disposer d'une **référence indépendante** (le vrai processeur) et **mesurer** l'écart de vitesse.

1. Le programme est projeté à ses adresses dans le processus hôte, avec les mêmes droits que dans la mémoire
   invitée. Le chargement réutilise le chargeur ELF (relocations, RELRO).
2. Chaque `syscall` (`0F 05`) trouvé par le désassemblage des sections de code est remplacé par `ud2`
   (`0F 0B`, même longueur). L'exécution est refusée si un octet de code ne peut pas être décodé ou si des
   octets exécutables se trouvent hors des sections de code : un `syscall` caché passerait sinon au
   système hôte.
3. Le programme s'exécute sur un thread dédié, avec une pile dédiée de 1 Mio. Le piège `ud2` est traité par
   un gestionnaire SIGILL sous Linux, ou par un gestionnaire d'exceptions vectorisé sous Windows. Ce
   gestionnaire réalise l'appel de l'ABI de test puis reprend après l'instruction. Une faute ou un délai
   dépassé (60 s par défaut) arrête le programme et rend la main à l'hôte.
4. L'exécution native est refusée si l'hôte n'est pas x86-64 ou s'il manque une extension requise par les
   programmes (AVX2, FMA, BMI1/2, POPCNT, SSE4.2).

**Il n'y a pas d'isolation** : le code s'exécute avec les droits de PS5 Virtual. Ce mode est donc réservé
aux programmes de test du projet, demandé explicitement (`--native`, `--compare`) et confirmé dans
l'interface pour tout autre fichier. **Windows** : le chemin par gestionnaire d'exceptions vectorisé est
compilé (MinGW), mais il n'a pas pu être exécuté ici.

## 4. Mesures (Release, Xeon 2,1 GHz du conteneur de développement, 1 thread)

`ps5v-cli x86run tests/x86/bin/benchmark-static.elf --compare` (59,9 millions d'instructions) :

| | Interpréteur | Exécution native |
|---|---|---|
| Temps | 0,48 à 0,52 s | 0,0074 à 0,0091 s |
| Vitesse | 116 à 135 MIPS | ≈ 6 600 à 8 700 MIPS (estimation) |
| Rapport | **53 à 76 fois plus lent** que l'exécution native (6 passes, statique et PIE) | référence |

La vitesse native est estimée en divisant le même nombre d'instructions par le temps natif. Les variations
viennent de la machine virtuelle de développement. Pour comparaison, l'interpréteur PVX-1 tourne à
~124 MIPS sur la même machine.

Le profilage (callgrind) a guidé deux optimisations : le chaînage des blocs (avant, une recherche dans la
table de hachage avait lieu toutes les 4 instructions) et une table de parité, qui remplace un comptage de
bits logiciel. Elles ont fait passer l'interpréteur d'environ 90 à environ 125 MIPS.

**v0.6** : la recompilation dynamique des blocs fréquents (`src/x86/X86Jit`, active par défaut dans
`x86run`, sauf `--no-jit`) exécute `benchmark` en 0,032 s au lieu de 0,49 s (×15), soit 4,3 fois plus
lentement que le natif. `--compare` mesure toujours l'interpréteur seul. Détails, validation et mesures :
[x86-performance.md](x86-performance.md).

## 5. Utilisation

```bash
ps5v-cli x86run tests/x86/bin/relocations-pie.elf            # interpréteur (code de sortie du programme)
ps5v-cli x86run tests/x86/bin/benchmark-static.elf --compare # interpréteur puis natif : sorties et temps
ps5v-cli x86run tests/x86/bin/simd-static.elf --native       # natif seul (sans isolation)
ps5v-cli x86run tests/x86/bin/spin-static.elf --max 1000000 --trace 8
```

Codes de sortie : celui du programme, sinon 3 = faute, 4 = instruction non prise en charge, 5 = budget ou
délai épuisé, 6 = résultats différents (`--compare`).

Dans l'interface, la page **Analyse x86-64** propose les boutons *Exécuter* (case *Recompilation
dynamique* à côté, v0.6) et *Comparer avec l'exécution native*. Pour l'automatisation : `PS5Virtual --analyze <elf> --analyze-run`.

## 6. Limites et suite

- Un seul cœur, mode utilisateur 64 bits, sans TLS (FS/GS), sans allocation dynamique ni threads : l'ABI de
  test se limite à exit, putchar et puts.
- L'interpréteur seul reste 50 à 75 fois plus lent que le natif ; la recompilation dynamique de la v0.6
  réduit l'écart à ×4,3 sur `benchmark` ([x86-performance.md](x86-performance.md)).
- La v0.5 a ajouté threads, TLS et mémoire dynamique ([x86-system.md](x86-system.md)) ; prochaine étape
  proposée : voir [roadmap.md](roadmap.md).
