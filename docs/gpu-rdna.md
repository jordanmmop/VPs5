# Sous-ensemble de l'ISA RDNA 2 (gfx1030) (v0.10)

Première ISA de GPU **réelle et publique** du projet : un sous-ensemble du jeu d'instructions **RDNA 2**
documenté par AMD (« RDNA 2 Instruction Set Architecture »), cible LLVM `gfx1030`. Le projet le décode,
l'interprète par vagues de 32 voies et le traduit en SPIR-V pour Vulkan.

Ce que cela **n'est pas** :
- ce ne sont **pas** des shaders de la PS5 : le GPU de la PS5 est une variante d'architecture AMD dont les
  détails ne sont pas publiés, et aucun shader, outil ou donnée de la PS5 n'est utilisé ;
- les programmes exécutés sont des **shaders écrits pour le projet** (`tests/rdna/*.ll`, en LLVM IR) et
  compilés par le **backend AMDGPU libre de LLVM** (`llc -march=amdgcn -mcpu=gfx1030`) ;
- la sémantique des instructions est écrite d'après la documentation publique et **n'a pas été vérifiée
  sur un vrai GPU RDNA 2** (voir §6 pour ce qui est vérifié, et comment).

## 1. Chaîne d'outils (`scripts/rdna-opcodes.py`, `scripts/rdna-references.py`)

- **Numéros d'opcodes** : chaque instruction du sous-ensemble est assemblée par `llvm-mc` (LLVM 18) et son
  numéro est relu dans l'encodage produit ; rien n'est recopié à la main
  (`src/gpu/rdna/RdnaOpcodes.inc`, 257 instructions).
- **Références** (versionnées, pour compiler et tester sans LLVM) : pour chaque shader, `llc` produit
  l'objet ; on garde le code de la fonction (`tests/rdna/bin/*.bin`), son listage `llvm-objdump`
  (`tests/rdna/expected/*.txt`) et le mode flottant lu dans `.AMDGPU.config`. Une liste de 3 387
  instructions du sous-ensemble aux opérandes variés (`tests/rdna/isa-subset.s`, lignes acceptées par
  `llvm-mc`) et 15 instructions hors sous-ensemble (`refused.s`) sont produites de la même façon.
- **Programme invité** : `tests/x86/src/rdna_shaders.h` contient le code des 7 shaders, que le programme
  x86-64 `rdna` charge par le paquet `LOAD_RDNA`.

## 2. Convention de programme (celle du projet, pas celle d'un pilote réel)

Fonction `amdgpu_ps` avec l'attribut `"InitialPSInputAddr"="65535"` (toutes les entrées gardent leur
registre, vérifié dans `.AMDGPU.config` par le script) :

| Registres | Contenu |
|---|---|
| `s[0:7]`, `s[8:15]`, `s[16:23]`, `s[24:31]` | descripteurs des textures 0 à 3. **Contenu conventionnel du projet** (pas le format réel des descripteurs RDNA 2) : mot 0 = numéro de texture, mot 1 = largeur, mot 2 = hauteur (0 × 0 : pas de texture), le reste à 0 |
| `s32`–`s39` | les 8 constantes du dessin |
| `v0`, `v1`, `v2`, `v3` | x, y du pixel, numéro du triangle, couleur du premier sommet |
| `v4`–`v7` | couleur interpolée R, G, B, A (flottants) |
| sortie | fin du code (l'épilogue du pilote suivrait) : `v0`–`v3` flottants convertis comme OUTF (§ PVS), ou `v0` couleur RGBA8 compactée (fonction qui rend un `float` obtenu par `bitcast`) |

Wave32 uniquement. `image_load` (2D) lit des texels RGBA8 convertis en flottants `c / 255`, et 0 hors de
la texture. Le paquet `LOAD_RDNA` (`0x0A`) donne : numéro (0 à 15), options (bit 0 : couleur compactée ;
bits 15–8 : `FLOAT_MODE` du programme), puis le code ; `DRAW_PROGRAM` dessine ensuite comme avec un
programme PVS.

## 3. Décodeur (`src/gpu/rdna/RdnaDecoder.cpp`)

Formats SOP1, SOP2, SOPK, SOPC, SOPP, VOP1, VOP2, VOPC, VOP3 (y compris VOP3B et les formes `_e64`) et
MIMG ; registres scalaires, `vcc`, `m0`, `null`, `exec`, constantes intégrées entières et flottantes,
littéral 32 bits, modificateurs `neg` / `abs`, `clamp`, `omod`. Le texte produit suit la syntaxe de
`llvm-objdump` (suffixes `_e32` / `_e64`, `s_waitcnt`, champs MIMG…).

**Refus explicite**, avec l'octet et la raison, de tout ce qui sort du sous-ensemble : autres formats
(mémoire FLAT / GLOBAL / DS / SMEM / MUBUF, export, VOP3P, interpolation), opcodes non retenus (par
exemple `v_div_scale_f32`, `v_fract_f32`, opérations 16 ou 64 bits, wave64), **opérations entre voies**
(DPP, SDWA, `v_mbcnt`, `s_wqm`), `op_sel`, `neg` / `abs` sur une instruction entière, masque de voies
ailleurs que dans un registre scalaire, `image_load` autre que 2D ou avec `tfe` / `lwe` / `a16` / `d16`.

## 4. Interprète de référence (`src/gpu/rdna/RdnaInterpreter.cpp`)

Vagues de 1 à 32 pixels (les pixels d'un triangle, dans l'ordre du balayage ; vagues partielles au bord),
masque **EXEC**, **VCC**, **SCC**, **M0**, registres scalaires et vectoriels, branchements (`s_branch`,
`s_cbranch_scc0/1`, `vccz/nz`, `execz/nz`), écritures de masque où les voies inactives valent 0. Les
instructions VALU n'agissent que sur les voies actives. `FLOAT_MODE` est respecté : arrondi au plus proche
seulement (les autres modes sont refusés), dénormaux d'entrée et de sortie ramenés à 0 quand le mode le
demande (c'est le mode des 7 shaders compilés). Budget : 2²² instructions par vague, au-delà la vague est
arrêtée avec une erreur.

Choix faits faute de vérification sur matériel, documentés et appliqués à l'identique par la traduction :
`v_rcp_f32`, `v_rsq_f32`, `v_sqrt_f32` correctement arrondis (le matériel donne une approximation à
1 ulp) ; `v_min/max_f32` : un NaN donne l'autre opérande, −0 < +0 ; `v_med3_f32` défini comme
max(min(a, b), min(max(a, b), c)) ; `v_cmp_class_f32` sur les bits bruts ; `v_mad_i64_i32` refusé
quand sa retenue est utilisée.

## 5. Traduction en SPIR-V (`src/gpu/rdna/RdnaSpirv.cpp`)

- **Une invocation = une voie** : la vague dont seule cette voie est active. Les masques (EXEC, VCC,
  résultats de comparaison, retenues) sont des valeurs de 32 bits dont le bit 0 est cette voie. Du code
  compilé correctement pour n'importe quel masque EXEC (une vague partielle au bord d'un triangle doit
  fonctionner) et sans opération entre voies (refusées) donne à chaque voie le même résultat que dans une
  vague complète. C'est vérifié directement : chaque shader donne la même image avec des vagues de 32, 7
  et 1 voie.
- **Branchements quelconques** : les blocs de base deviennent les cas d'un `OpSwitch` sur un numéro de
  bloc, dans une seule boucle `OpLoopMerge` : du SPIR-V structuré quel que soit le graphe du code machine.
- **Flottants** : vidage des dénormaux écrit explicitement selon `FLOAT_MODE` (le résultat ne dépend pas
  de ce que fait le GPU) ; `min` / `max` / conversions de l'ISA écrits avec des sélections.
- **Conversion UNORM8 → flottant d'`image_load`** : Vulkan en laisse la méthode à l'implémentation
  (mesuré : llvmpipe calcule `c × (1/255)`, à 1 ulp de `c / 255` pour 126 des 256 valeurs). La traduction
  retrouve l'octet exactement (`round(f × 255)`) et lit `c / 255` dans une table de 256 constantes.
- **Multiplication-addition fusionnée** (`v_fma_f32`, `v_fmac`, `v_fmamk`, `v_fmaak`) : le `Fma` de
  GLSL peut arrondir deux fois (mesuré : llvmpipe fait produit puis somme sur 100 % des pixels, résultat
  différent du fusionné sur 31 %). Quand le GPU a les doubles (`shaderFloat64`), la traduction calcule le
  produit exact en double, arrondit la somme « à l'impair » (erreur de TwoSum) puis en simple : résultat
  correctement arrondi (Boldo et Melquiond). Sans doubles, `Fma` est utilisé et l'écart est mesuré
  (`PS5V_GPU_NO_FLOAT64=1` pour le voir).
- Limites de Vulkan qui restent : **signe des zéros** non garanti (llvmpipe rend `+0` pour `−3,5 × 0`) ;
  précision de `v_rcp` / `v_rsq` / `v_sqrt` et de l'interpolation laissée au GPU.

## 6. Validation

| Vérification | Résultat (llvmpipe) |
|---|---|
| Décodage de 3 387 instructions du sous-ensemble (opérandes, constantes, littéraux, modificateurs) | texte **identique** à `llvm-objdump` |
| Décodage des 7 shaders compilés par LLVM (249 instructions) | **identique** à `llvm-objdump` |
| 15 encodages hors sous-ensemble | tous **refusés**, avec l'octet et la raison |
| Interprète : chaque shader comparé à un modèle C++ de **sa source** LLVM IR (2 257 pixels chacun, 16 à 2 227 couleurs) | **identiques** |
| Vagues de 32, 7 et 1 voie | mêmes images (exécution par voie légitime pour ces shaders) |
| `spirv-val` sur la traduction des 7 shaders, avec et sans FMA en doubles | modules valides |
| Vulkan contre interprète, 7 shaders (6 144 pixels chacun) | **identiques** |
| Programmes RDNA 2 aléatoires couvrant le sous-ensemble (encodés par le test, relus par le décodeur ; tous les registres repliés dans la couleur, NaN et ±0 ramenés à 0) : entiers / flottants exacts | entiers : 1 000 programmes, 151 instructions différentes, 6,1 M pixels, **identiques** ; flottants : 1 000 programmes, 192 instructions différentes, 6,1 M pixels, **identiques** |
| Idem avec `v_rcp`, `v_rsq`, `v_sqrt` et la couleur interpolée, mesuré | 1 000 programmes, 196 instructions différentes : 1 216 172 pixels sur 6,1 M différents (20 %), 638 programmes concernés — précision laissée au GPU, puis amplifiée par les bits repliés |
| Programme x86-64 `rdna` (7 shaders chargés, 24 images d'animation, 3 refus volontaires) | sortie **identique** à celle calculée indépendamment par `scripts/x86-test-outputs.py rdna` **à partir des sources LLVM IR** (arithmétique float32 émulée exactement) ; en mode `compare`, 254 144 pixels, 0 différent |
| Contre-épreuves | `s_cselect_b32` inversé dans l'interprète → images fausses sur les deux Mandelbrot (modèles des sources) ; `v_bfe_i32` sans extension de signe dans la traduction → détecté par les programmes aléatoires (aucun shader compilé ne l'utilise) ; constante intégrée décalée dans le décodeur → 243 écarts avec `llvm-objdump` |

Écarts trouvés pendant la mise au point et leur cause : conversion UNORM8 de llvmpipe (corrigée par la
table), FMA non fusionné (corrigé par les doubles), signe des zéros (limite de Vulkan, mesurée), couleur
interpolée (précision du GPU, mesurée). La campagne de 1 000 programmes a trouvé une erreur commune à
l'interprète **et** à la traduction : `s_bfe_u32` / `s_bfe_i32` / `v_bfe_*` quand décalage + largeur
dépasse 32 (les deux rendaient 0 au lieu des bits restants, étendus en signe pour `_i32`) et largeur 0 ;
corrigée des deux côtés, cas limites ajoutés (`RdnaVulkanTest.BitFieldExtractEdgeCases`). Valeurs attendues
calculées à la main ; celles qui s'écrivent avec les intrinsèques `llvm.amdgcn.ubfe` / `sbfe` (largeur sur
5 bits, celle de `v_bfe`) sont celles de l'évaluation constante de LLVM 18 (`opt -passes=instcombine`) ;
la largeur sur 7 bits de `s_bfe` (32, 40) n'y est pas représentable. Une erreur dans un shader source (`gcd.ll` lisait l'élément 1 d'un
chargement `dmask:0x2`, indéfini, que LLVM remplaçait par NaN) a été trouvée en lisant le code produit.

## 7. Mesures (Release, Xeon 2,3 GHz, 4 threads ; Vulkan = llvmpipe)

`PS5V_SHADER_BENCH=1 ps5v_unit_tests --gtest_filter=RdnaVulkanTest.Throughput`, surface 1024 × 768 :

| Shader | Interprète (vagues de 32) | Vulkan | Chargement et traduction |
|---|---|---|---|
| `mandelbrot_int` (45 instructions, boucle divergente) | 0,31 s (2,5 M pixels/s) | 0,009 s (86 M pixels/s) | 2 ms |
| `mandelbrot_float` (47 instructions, texture) | 0,99 s (0,8 M pixels/s) | 0,025 s (31 M pixels/s) | 10 ms |
| `blur` (44 instructions, 25 lectures de texture, boucles uniformes) | 0,96 s (0,8 M pixels/s) | 0,069 s (11 M pixels/s) | 8 ms |
| `shading` (31 instructions, FMA, racine corrigée) | 0,18 s (4,5 M pixels/s) | 0,005 s (173 M pixels/s) | 4 ms |

## 8. Limites

- Pixels seulement : ni shaders de sommets, ni calcul (compute), ni mémoire autre que `image_load` 2D, ni
  LDS, ni barrières, ni opérations entre voies, ni wave64, ni 16 / 64 bits, ni `v_div_*`, ni export (la
  sortie suit la convention du projet).
- Descripteurs de texture au format du projet, pas au format réel.
- Sémantique non vérifiée sur un vrai GPU RDNA 2 ; comparaisons Vulkan faites sur llvmpipe seulement.
