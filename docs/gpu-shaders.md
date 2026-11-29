# Shaders de pixels expérimentaux (v0.9, branches et boucles en v0.10)

Suite du [processeur de commandes graphiques](gpu-commands.md) : les programmes de test x86-64 fournissent
des **shaders de pixels** écrits dans un petit langage machine, les chargent et dessinent avec eux. Chaque
programme est **interprété sur le processeur** (référence) et **traduit en SPIR-V** pour Vulkan ; les
images des deux exécutions sont **comparées pixel à pixel**. Les shaders lisent des **textures** (les
surfaces) et une commande de **présentation** affiche une surface dans la fenêtre de l'émulateur.

Ce que cela **n'est pas** : l'émulation des shaders de la PS5. Le jeu d'instructions (« PVS ») est
**inventé pour le projet** : ni l'encodage, ni les registres, ni la sémantique de l'ISA RDNA 2 d'AMD, ni
aucune donnée de la PS5. Il sert à construire et valider la chaîne *programme invité → interprète de
référence / traduction SPIR-V → comparaison*, qui servira plus tard à des ISA réelles publiées.

## 1. La machine PVS (`src/gpu/ShaderIsa.h`)

Un programme s'exécute **une fois par pixel couvert** d'un triangle de `DRAW_PROGRAM`.

- **32 registres** `r0`–`r31` de 32 bits, sans type : chaque instruction dit si elle les lit comme entiers
  (complément à deux) ou comme flottants IEEE simple précision.
- **Flot de contrôle structuré** (v0.10) : `IF a … [ELSE …] ENDIF`, `LOOP n … ENDLOOP` (au plus n
  itérations, 1 ≤ n ≤ 65 536) et `BREAK a`, imbriqués jusqu'à 8 niveaux ; pas de saut arbitraire. Les blocs
  `REP n … ENDREP` (1 ≤ n ≤ 64, non imbriqués) sont **déroulés** au chargement. Au plus 256 instructions
  écrites, 4 096 une fois déroulées, et **au plus 2²⁰ instructions exécutées par pixel dans le pire cas**
  (vérifié au chargement : chaque pixel se termine).
- **Entrées** au début de chaque pixel :

| Registres | Contenu |
|---|---|
| `r0`, `r1` | x, y du pixel (entiers) |
| `r2` | numéro du triangle dans le dessin (0, 1, 2…) |
| `r3` | couleur du premier sommet du triangle (RGBA8 compacté) ; c'est aussi la couleur de sortie initiale |
| `r4`–`r7` | couleur des sommets **interpolée**, canaux R, G, B, A en flottant (0 à 1) |
| `r8`, `r9` | centre du pixel x + 0,5, y + 0,5 (flottant) |
| `r10`–`r17` | les 8 constantes du dessin |
| `r18`–`r31` | 0 |

- **Encodage** : 2 mots par instruction, `[code:8 | d:8 | a:8 | b:8]` puis un mot `imm`. Pour les
  instructions à deux opérandes, `b = 0xFF` prend `imm` comme second opérande.

### Instructions

Entiers (arithmétique modulo 2³², exacte partout par construction) :

| Code | Instruction | Effet |
|---|---|---|
| `0x00` | NOP | rien |
| `0x01` | MOVI d, imm | d = imm |
| `0x02` | MOV d, a | d = a |
| `0x10`–`0x15` | IADD, ISUB, IMUL, IAND, IOR, IXOR d, a, b | opération modulo 2³² |
| `0x16`–`0x18` | SHL, SHR, SAR d, a, b | décalage de `b & 31` (SAR : arithmétique) |
| `0x19`, `0x1A` | IMIN, IMAX d, a, b | minimum, maximum signés |
| `0x1B`, `0x1C` | UDIV, UREM d, a, b | quotient, reste non signés ; **0 si b = 0** |
| `0x1D`–`0x1F` | ILT, ULT, IEQ d, a, b | 1 si a < b (signé, non signé), si a = b ; sinon 0 |
| `0x20` | SEL d, a, b, imm | d = (a ≠ 0) ? r[b] : r[imm] (`imm` est un numéro de registre) |

Flottants :

| Code | Instruction | Effet |
|---|---|---|
| `0x30`–`0x33` | FADD, FSUB, FMUL, FDIV d, a, b | arrondi au plus proche ; **jamais fusionnés** en fma |
| `0x34`, `0x35` | FMIN, FMAX d, a, b | `b < a ? b : a` et `a < b ? b : a` (comparaison puis choix : a si non ordonné) |
| `0x36`, `0x37` | FLT, FEQ d, a, b | 1 si a < b, si a = b (comparaison ordonnée : NaN → 0) |
| `0x38`–`0x3A` | FSQRT, FFLOOR, FABS d, a | racine, partie entière inférieure, valeur absolue (bit de signe à 0) |
| `0x3B` | ITOF d, a | entier signé → flottant (arrondi au plus proche) |
| `0x3C` | FTOI d, a | flottant → entier signé, troncature ; NaN → 0 ; borné à [−2³¹, 2 147 483 520] |

Textures, sortie, répétition :

| Code | Instruction | Effet |
|---|---|---|
| `0x40` | TEX d, a, b, imm | texel (a mod l, b mod h) de la texture de l'emplacement `imm` (0–3), RGBA8 compacté ; **0** si l'emplacement est vide. Modulo **non signé** : les coordonnées « se répètent » |
| `0x41` | TEXF d, a, b, imm | TEX aux coordonnées FTOI(⌊a·l⌋), FTOI(⌊b·h⌋) (a, b flottants : 0 à 1 couvre la texture) |
| `0x42` | UNPF d, a | d..d+3 = canaux R, G, B, A de a, chacun × float(1/255) |
| `0x50` | OUT a | couleur de sortie = a (RGBA8 compacté) |
| `0x51` | OUTF a | couleur = a..a+3 en flottants : NaN et négatifs → 0, au-delà de 1 → 1, × 255, arrondi pair |
| `0x52` | DISCARD a | si a ≠ 0, le pixel n'est pas écrit |
| `0x60`, `0x61` | REP n (n dans imm), ENDREP | répète le bloc n fois (déroulé) |
| `0x62`, `0x63`, `0x64` | IF a, ELSE, ENDIF | partie IF si a ≠ 0, sinon partie ELSE (facultative) |
| `0x65`, `0x67` | LOOP n (n dans imm), ENDLOOP | répète le corps au plus n fois ; le compteur repart de 0 à chaque entrée dans la boucle |
| `0x66` | BREAK a | si a ≠ 0, sort de la boucle la plus intérieure (le reste de l'itération n'est pas exécuté) |

La validation (`buildShaderProgram`) refuse, avec la raison et le numéro d'instruction : code inconnu,
registre hors de `r0`–`r31` (y compris `d+3` pour UNPF et `a+3` pour OUTF), emplacement de texture > 3,
REP de 0 ou plus de 64, REP imbriqué, ENDREP seul, REP sans fin, programme vide, nombre de mots impair, plus
de 256 instructions, plus de 4 096 une fois déroulé ; et pour le flot de contrôle : ELSE / ENDIF /
ENDLOOP sans leur IF ou LOOP, deux ELSE, BREAK hors boucle, IF ou LOOP sans fin, LOOP de 0 ou plus de
65 536 itérations, plus de 8 niveaux, bloc REP qui ouvre ou ferme un IF / LOOP de l'extérieur, programme
trop coûteux dans le pire cas. Un programme est dit **flottant** s'il contient une instruction flottante,
ou s'il lit `r4`–`r9` avant de les écrire (seules les écritures hors de tout IF / LOOP comptent comme
certaines).

## 2. Paquets (format PVG, `src/gpu/GpuCommands.h`)

| Code | Paquet | Mots | Effet |
|---|---|---|---|
| `0x07` | LOAD_PROGRAM | id, puis les mots du programme | charge le programme 0 à 15 (validé, déroulé) ; le recharger remplace l'ancien |
| `0x08` | DRAW_PROGRAM | surface, programme, tex0–tex3, c0–c7, nombre, adresse (2 mots) | triangles (sommets de `DRAW`) dessinés par le programme ; texN = surface liée à l'emplacement N ou `0xFFFFFFFF` (aucune) ; c0–c7 → `r10`–`r17` |
| `0x09` | PRESENT | surface | présente la surface (fenêtre de l'émulateur, `--gpu-frames`) |

Refus explicites en plus de ceux de la v0.8 : numéro de programme absent ou > 15, programme invalide (raison
de la validation recopiée), programme non chargé, surface de texture inexistante, **surface lue et dessinée
à la fois** (texture = destination : comportement non défini dans Vulkan, refusé plutôt qu'à moitié pris en
charge), mauvais nombre de mots. Côté programme invité : `tests/x86/src/ps5v_gpu.h` (`pvs`,
`pvg_load_program`, `pvg_draw_program`, `pvg_present`).

## 3. Deux exécutions

- **Référence** (`runShader`, `src/gpu/ShaderProgram.cpp`) : interprète instruction par instruction, définit
  la sémantique ci-dessus. Couleur interpolée : moyenne barycentrique exacte (en double) arrondie une fois en
  flottant.
- **Branches et boucles en SPIR-V** (v0.10) : les registres deviennent des variables de fonction (les
  valeurs écrites dans une branche ou une boucle atteignent la suite sans nœuds phi ; le compilateur du
  pilote les remet en registres). IF → `OpSelectionMerge` + `OpBranchConditional` ; LOOP → `OpLoopMerge`
  avec un compteur, bloc de continuation qui compte l'itération et revient à l'en-tête ; BREAK → sélection
  dont une branche sort de la boucle. Les valeurs calculées une seule fois (tailles des textures) sont lues
  dans le bloc d'entrée : une valeur définie dans une branche ne domine pas son usage après la branche —
  erreur réelle trouvée par les programmes aléatoires (Vulkan rendait 0 sur toute l'image) et par
  `spirv-val`, corrigée, avec un test de non-régression.
- **Vulkan** (`src/gpu/SpirvShader.cpp`, `VulkanGpu`) : le programme déroulé est traduit **directement en
  mots SPIR-V 1.0** (aucun compilateur de shaders à l'exécution) : chaque registre devient une valeur SSA,
  les opérations flottantes portent la décoration `NoContraction` (pas de fusion en fma), FMIN / FMAX / FTOI /
  UDIV / TEX / OUTF reproduisent les cas limites de la référence (comparaison + choix, garde de division par
  zéro, bornes, modulo avec garde, `RoundEven`). DISCARD devient un `OpKill` conditionnel. Interface : couleur
  du premier sommet et numéro de triangle en `flat`, couleur interpolée, `FragCoord` ; constantes et tailles
  des textures en *push constants* (16 mots) ; 4 images échantillonnées lues par `texelFetch` (au plus
  proche, sans filtrage), un emplacement vide reçoit une image 1×1 noire. Un pipeline par programme, gardé
  tant que le programme rechargé a la même empreinte. Les surfaces servent à la fois de cible et de texture.

**Exact et mesuré.** Entiers, TEX, DISCARD, OUT : identiques par construction, toute différence est une
erreur. FADD, FSUB, FMUL, conversions, comparaisons, FLOOR : arrondis exactement définis par Vulkan, sauf
les dénormaux qu'un GPU peut ramener à 0 (llvmpipe le fait ; la référence suit IEEE et les garde). FDIV et FSQRT : Vulkan tolère une erreur (2,5 ulp pour la
division) ; la couleur interpolée dépend de la précision d'interpolation du GPU. Le processeur de commandes
marque donc une surface comme **flottante** quand un programme flottant y dessine (ou qu'elle reçoit par
copie ou par texture des pixels flottants ou interpolés) : en mode `compare`, ses écarts sont **mesurés**
(`maxDifferenceFloat`) ; sur les autres surfaces, tout écart compte comme une différence (code de sortie 6 de
`ps5v-cli`).

## 4. Affichage

`PRESENT` compte une image et la remet au *présentateur* :
- **interface** (page *Analyse x86-64*) : vue « Écran » mise à jour pendant l'exécution, agrandie d'un
  facteur entier sans lissage, avec le numéro de l'image et le nombre d'images par seconde ; au plus
  60 lectures par seconde (les autres présentations sont comptées, pas relues). Case **60 images/s** :
  chaque présentation attend 1/60 s après la précédente, comme un rafraîchissement d'écran, pour qu'une
  animation garde son rythme ;
- **ligne de commande** : `ps5v-cli x86run … --gpu-frames DIR` écrit chaque image présentée
  (`frame00001.png`…).

L'image présentée est celle de la référence (ou de Vulkan quand il est seul) ; il n'y a pas encore de
présentation directe d'une image Vulkan dans une fenêtre (chaîne d'échange), voir les limites.

## 5. Validation

| Vérification | Résultat (llvmpipe) |
|---|---|
| Validation : 16 programmes mal formés | tous refusés avec leur raison |
| Sémantique de référence : cas limites de chaque instruction (division par 0, décalages ≥ 32, NaN, ±0, bornes de FTOI, arrondi pair, répétition des textures) | valeurs attendues calculées à la main ou avec numpy float32 |
| `spirv-val --target-env vulkan1.0` sur la traduction d'un programme qui contient toutes les instructions et de programmes aléatoires | 1 001 modules, tous valides |
| **Chaque instruction seule**, sur tous les pixels, résultat de 32 bits écrit comme pixel (opérandes variés, valeurs spéciales des entiers) | **identiques bit à bit**, FDIV et FSQRT compris |
| Instructions flottantes sur des **motifs de 32 bits quelconques** (dénormaux, très grands nombres, infinis), mesuré | différences sur FADD, FSUB (1 ulp, 9 pixels sur 6 144), FMUL, FDIV, FSQRT (≈ 8 % des pixels), FFLOOR (1 %), résultats ramenés à 0 ou devenus infinis ; **aucune** une fois les dénormaux ramenés à 0 des deux côtés : llvmpipe ramène les dénormaux à 0, ce que Vulkan permet |
| Couleur interpolée `r4`–`r7` en bits, mesuré | diffère sur 64 à 97 % des pixels, au plus **375 ulp** (≈ 6·10⁻⁶, bien moins qu'un pas de 1/255) |
| Programmes **entiers** aléatoires (TEX, SEL, DISCARD, REP ; les trois quarts replient tous les registres dans la couleur) | 1 000 programmes, 6,1 M pixels : **identiques** |
| Programmes **flottants** aléatoires sans FDIV, FSQRT ni couleur interpolée (registres typés ; bits exacts repliés dans la couleur, NaN et, depuis la v0.10, ±0 remplacés par 0) | 1 000 programmes, 6,1 M pixels : **identiques** |
| Programmes flottants avec FDIV, FSQRT et couleur interpolée (couleur par OUTF), mesuré | 1 000 programmes (générateur de la v0.10) : 8 385 pixels sur 6,1 M différents (0,14 %, 128 programmes), écart max **255** ; en v0.9, avec les programmes de l'ancien générateur : 2 553 pixels (146 programmes), écart max 182, et sans couleur interpolée 2 341 pixels, écart max **1** (dénormaux). Les grands écarts viennent d'un écart d'interpolation minuscule qu'une comparaison, FFLOOR, FTOI ou TEXF transforme en autre branche ou autre texel |
| Programme x86-64 **`shaders`** (6 programmes, 53 dessins, 49 images présentées, 4 refus volontaires) | sortie **identique** à celle calculée indépendamment par `scripts/x86-test-outputs.py shaders` (interprète Python de la partie entière, écrit à partir de ce document) ; en mode `compare` : 2,5 M pixels comparés, 0 différent, surface flottante comprise ; mêmes images avec et sans recompilation dynamique, sur 1 à 4 cœurs |
| Programme `shaders` en ligne de commande, 90 exécutions (statique / PIE ; 1, 2, 4 cœurs ; référence, Vulkan, compare) | sortie toujours identique à celle de Python, code de sortie 0 |
| Branches et boucles (v0.10) : 16 constructions mal formées refusées ; sémantique (IF / ELSE, LOOP, BREAK de la boucle intérieure, compteur remis à 0, DISCARD dans une branche, REP autour d'une boucle) | conforme |
| Programmes aléatoires **avec branches et boucles** (imbriquées jusqu'à 4 niveaux, typés pour que les branches ne mélangent pas entiers et flottants) | entiers : 1 000 programmes, 2 230 IF / LOOP (pire cas 7 795 instructions par pixel), 6,1 M pixels : **identiques** ; flottants sans FDIV, FSQRT ni interpolation : 1 000 programmes, 2 351 IF / LOOP, 6,1 M pixels : **identiques** (après avoir ramené ±0 à 0 dans le repli : 4 programmes rendaient `−0` en référence et `+0` sur llvmpipe, que Vulkan permet) ; avec FDIV, FSQRT et interpolation, mesuré : 10 363 pixels différents (0,17 %, 163 programmes), écart max 255 |
| Programmes écrits à la main : Mandelbrot entier et flottant (LOOP 64 + BREAK), PGCD (IF / ELSE dans une boucle, jusqu'à 6 010 instructions par pixel), DISCARD dans des IF imbriqués | **identiques** à Vulkan |
| Contre-épreuves | SAR traduit en décalage logique → détecté par les programmes entiers ; FFLOOR traduit en arrondi au plus proche → **non** détecté par 48 programmes flottants aléatoires (le résultat était écrasé avant la sortie), d'où le test « chaque instruction seule », qui le détecte ; SAR faussé dans l'interprète Python → empreinte de Mandelbrot différente |

## 6. Mesures (Release, Xeon 2,3 GHz, 4 threads ; Vulkan = llvmpipe)

`PS5V_SHADER_BENCH=1 ps5v_unit_tests --gtest_filter=ShaderVulkanTest.Throughput` :

| Charge (surface 1024×768, triangles couvrant tout) | Référence (interprète) | Vulkan (llvmpipe) |
|---|---|---|
| Mandelbrot entier, 286 instructions par pixel, 2 dessins | 1,00 s (1,6 M pixels/s, 448 M instructions/s) | 0,013 s (118 M pixels/s) |
| Programme entier court + texture (5 instructions), 10 dessins | 0,25 s (31 M pixels/s) | 0,043 s (183 M pixels/s) |
| Programme flottant sur la couleur interpolée (8 instructions), 10 dessins | 0,43 s (18 M pixels/s) | 0,028 s (283 M pixels/s) |
| Traduction d'un programme (~30 instructions) | 0,06 ms PVS → SPIR-V (~1 900 mots) | 2,9 ms au total avec la création du pipeline par le pilote |

La référence est un interprète simple : elle sert à juger. Vulkan, même exécuté par le processeur, est
6 à 75 fois plus rapide selon la longueur du programme. Programme `shaders` complet en mode `compare` :
0,58 s (4,9 M instructions x86-64, 58 soumissions).

## 7. Limites

- Langage inventé, flot de contrôle structuré seulement (pas de saut arbitraire ni d'appel) ; pas de
  shaders de sommets (positions fixées par les sommets), pas de mélange, de profondeur, de filtrage de
  texture, de mipmaps ni de formats autres que RGBA8.
- Une seule file Vulkan, soumission synchrone, barrière mémoire complète entre deux commandes.
- Pas de chaîne d'échange : l'écran de l'interface montre l'image relue (référence, ou Vulkan seul), au plus
  60 fois par seconde.
- Comparaisons faites sur **llvmpipe** uniquement : les GPU réels (dénormaux, précision de FDIV / FSQRT et
  de l'interpolation) restent à mesurer, ce que fait `--gpu compare`.
- Exécution native (`--native`) : appel 16 non pris en charge.
