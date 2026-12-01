# Sous-ensemble de l'ISA RDNA 2 (gfx1030) (v0.10, calcul en v0.11)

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

- Shaders de pixels (v0.10) et de calcul (v0.11, §9) ; ni shaders de sommets, ni wave64, ni 16 / 64 bits,
  ni `v_div_*`, ni export (la sortie des pixels suit la convention du projet), ni mémoire par adresse
  (`global_*`, `flat_*`, `s_load_*`).
- Descripteurs de texture et de tampon au format du projet, pas au format réel.
- Sémantique non vérifiée sur un vrai GPU RDNA 2 ; comparaisons Vulkan faites sur llvmpipe seulement.

## 9. Shaders de calcul (v0.11)

Toujours des **programmes écrits pour le projet** (`tests/rdna/cs_*.ll`, LLVM IR) compilés par le backend
AMDGPU de LLVM (`amdgpu_cs`, avec `-amdgpu-sdwa-peephole=0` pour que LLVM n'emploie pas SDWA, hors du
sous-ensemble) ; aucune donnée de la PS5.

### 9.1 Sous-ensemble ajouté (318 instructions en tout)

| Famille | Instructions |
|---|---|
| Mémoire scalaire | `s_buffer_load_dword`, `_dwordx2`, `x4`, `x8`, `x16` |
| Tampons bruts (MUBUF) | `buffer_load_dword` / `buffer_store_dword` (`x2`, `x3`, `x4`), `buffer_atomic_add / sub / smin / umin / smax / umax / and / or / xor`, `buffer_gl0_inv`, `buffer_gl1_inv` ; adressage `offen` / `off`, `offset`, `soffset`, `glc` / `slc` / `dlc` |
| LDS (DS) | `ds_read_b32 / b64`, `ds_read2_b32`, `ds_write_b32 / b64`, `ds_write2_b32`, `ds_add / sub / min / max / and / or / xor` (avec et sans `_rtn`) |
| Synchronisation | `s_barrier`, `s_waitcnt_vscnt / vmcnt / expcnt / lgkmcnt` |
| Entre voies | DPP16 sur VOP1 / VOP2 (`quad_perm`, `row_shl / shr / ror`, `row_mirror`, `row_half_mirror`, `row_share`, `row_xmask`, masques de rangée et de banc, `bound_ctrl`, `fi`), `v_readlane_b32`, `v_writelane_b32`, `v_readfirstlane_b32`, `v_mbcnt_lo / hi_u32_b32`, `v_permlane16_b32`, `v_permlanex16_b32`, `ds_bpermute_b32`, `ds_swizzle_b32` (modes masque de bits et permutation de quadruplets) |

Refusés explicitement (avec l'octet et la raison) : DPP8, SDWA, `ds_permute_b32`, `ds_swizzle` en mode
rotation / FFT, `idxen` (tampons indexés), tampons formatés (`buffer_load_format_*`, MTBUF), accès d'un
octet ou d'un demi-mot, GDS, `lds` et `tfe` des tampons, mémoire par adresse. Le texte du décodeur suit
`llvm-objdump`, y compris les formes symboliques `swizzle(...)` de `ds_swizzle_b32`.

### 9.2 Convention de programme (celle du projet)

- Un lancement lie au plus **4 tampons** : chacun est fait des octets d'une surface (lignes contiguës, mots de
  32 bits petit-boutistes). `s[4k:4k+3]` = descripteur du tampon k, **à notre format** : mot 0 =
  emplacement, mot 2 = taille en octets (`num_records`, comme un vrai descripteur brut), mots 1 et 3 à 0.
- `s16..s18` = numéro du groupe x, y, z ; `v0..v2` = numéro local x, y, z. Le shader les **déclare comme
  arguments** (`i32 inreg %gx`, `i32 %lx`...) : LLVM 18 plante (`SI Fix SGPR copies`) sur
  `llvm.amdgcn.workitem.id.x` en convention `amdgpu_cs` ; le compilateur LLPC d'AMD procède de même.
- Taille de LDS lue dans `COMPUTE_PGM_RSRC2.LDS_SIZE` (granules de 512 octets), mode flottant dans
  `COMPUTE_PGM_RSRC1.FLOAT_MODE` ; au plus **32 Kio** de LDS (limite de llvmpipe, fixée pour le projet).
- Paquets `LOAD_RDNA_CS` (0x0B) et `DISPATCH_RDNA` (0x0C), voir [gpu-commands.md](gpu-commands.md).

### 9.3 Interprète

Un groupe est découpé en vagues de 32 voies (x d'abord) ; chaque vague s'exécute jusqu'à son `s_barrier`
suivant, puis la suivante ; une vague terminée ne retient plus la barrière. Tampons : accès par mots de 4
octets alignés à `soffset + offset + vaddr` ; hors de `num_records` ou de la surface, lecture 0, écriture
et atomique ignorées (l'atomique rend 0) ; un accès **non aligné arrête le lancement** avec sa raison
(le matériel le ferait octet par octet : non pris en charge). `s_buffer_load` ignore les 2 bits bas de
l'adresse, comme le matériel. LDS mise à 0 au début de chaque groupe, hors limites : 0 / ignorée.
Opérations entre voies sur la vague complète ; une voie source inactive donne 0 (`ds_bpermute`,
`ds_swizzle`) ou suit `bound_ctrl` / `fi` (DPP, `v_permlane`) — **sémantique lue dans la documentation,
non vérifiée sur matériel** ; les shaders du projet les exécutent avec toutes les voies actives. Les
atomiques des voies d'une vague s'exécutent dans l'ordre des voies (l'ordre des valeurs rendues n'est pas
fixé sur un GPU : les tests n'en dépendent pas).

### 9.4 Traduction en SPIR-V : deux modèles

Les tampons sont les surfaces vues comme **images de stockage `R32_UINT`** (vue mutable de l'image RGBA8 ;
mot i en (i mod largeur, i / largeur)) ; le numéro d'emplacement vient du descripteur (indexation dynamique
d'un tableau d'images : `shaderStorageImageArrayDynamicIndexing`). La LDS est un tableau `Workgroup`.

- **Modèle « voie »** (groupe de plus de 32 fils, sans opération entre voies) : une invocation est une
  vague d'une voie, comme pour les pixels. `s_barrier` découpe l'exécution en **phases** : chaque
  invocation avance jusqu'à sa barrière suivante, puis toutes exécutent une barrière Vulkan placée en
  flot de contrôle uniforme ; la sortie de la boucle des phases est décidée par des drapeaux en mémoire
  partagée (trois, utilisés à tour de rôle), donc uniforme elle aussi.
- **Modèle « vague »** (groupe d'au plus 32 fils, une seule vague) : la voie est `LocalInvocationIndex`.
  Les masques de voies (comparaisons, retenues) sont de vrais votes de la vague et les lectures entre voies
  (DPP, `v_readlane`, `v_permlane`, `ds_bpermute`...) passent par un tableau partagé (deux zones à tour de
  rôle : une barrière par échange). Le flot de contrôle ne dépend alors que des registres scalaires,
  identiques dans toutes les voies, donc ces barrières sont en flot uniforme. Chaque instruction mémoire est
  suivie d'une barrière (les voies d'une vague l'exécutent ensemble).
- Opérations entre voies dans un groupe de **plusieurs vagues : refusées** (`DISPATCH_RDNA` les refuse pour
  tous les moteurs). Avec des sous-groupes Vulkan de 32 voies, elles seraient traduisibles ; llvmpipe impose
  des sous-groupes de 8 (`minSubgroupSize = maxSubgroupSize = 8`), et cette voie n'est pas écrite faute de
  pouvoir la vérifier ici.
- Écarts connus de la traduction : un accès non aligné y est ignoré (lecture 0) au lieu d'arrêter le
  lancement ; les voies inexistantes d'une vague incomplète ont des valeurs indéfinies pour `v_readlane`.

### 9.5 Validation

| Vérification | Résultat (llvmpipe) |
|---|---|
| Décodage du sous-ensemble étendu (4 586 instructions aux opérandes variés, dont DPP sous toutes ses formes et ~340 décalages de `ds_swizzle`) | texte **identique** à `llvm-objdump` |
| Décodage des 13 shaders compilés par LLVM (7 de pixels, 6 de calcul : 462 instructions) | **identique** à `llvm-objdump` |
| 24 encodages hors sous-ensemble | tous **refusés**, avec l'octet et la raison |
| Interprète : 6 shaders de calcul (réduction en LDS sur 2 vagues, somme préfixe sur 4 vagues, transposition par tuiles 2D, histogramme par atomiques LDS puis tampon, opérations de vague, équation de la chaleur en flottants avec halo en LDS et FMA) comparés à des **modèles C++ de leurs sources**, 4 jeux de données | **identiques** |
| Barrières retirées de la réduction (`s_barrier` → `s_nop`) | résultat faux : l'ordre entre vagues est bien imposé |
| `spirv-val` sur les traductions (chaque shader dans son modèle, et en modèle vague pour un groupe de 32 ; avec et sans FMA en doubles) | 22 modules valides |
| Vulkan contre interprète, 6 shaders × 3 jeux de données | 87 396 mots comparés, **0 différent**, et égaux aux modèles des sources |
| Programmes aléatoires de la v0.10 lancés en vagues de calcul (entrées différentes par voie, masques entiers repliés dans le résultat), entiers / flottants exacts | 1 000 programmes par catégorie, 6 groupes de 32 voies chacun : 192 000 voies comparées par catégorie, **0 différente** |
| Programme x86-64 **`compute`** (6 shaders, 45 lancements dont 40 pas de chaleur dans une soumission, 4 refus) | sortie **identique** à celle calculée indépendamment par `scripts/x86-test-outputs.py compute` **à partir des sources LLVM IR** (FMA exacte en fractions) ; en mode `compare`, 222 096 mots, 0 différent ; avec et sans recompilation dynamique |
| Contre-épreuves | DPP `row_shr` inversé dans l'interprète → `cs_wave` faux ; dans la traduction → 2 160 mots différents ; votes de vague remplacés par le seul bit de la voie → 3 830 mots différents, et 27 / 30 et 24 / 30 programmes aléatoires (après avoir replié les masques entiers : le générateur de la v0.10 ne lisait que le bit de sa voie et ne voyait rien) ; barrière des phases retirée → llvmpipe ne termine plus le lancement |

Erreurs trouvées pendant la mise au point : condition de la boucle de mise à 0 de la LDS calculée après
`OpLoopMerge` (SPIR-V invalide, trouvé par `spirv-val`) ; dans le programme de test x86, des envois qui
lisaient un tableau déjà réécrit (un envoi lit la mémoire au moment de la soumission) — trouvé par la
comparaison avec le calcul Python.

### 9.6 Mesures (Release, Xeon 2,3 GHz, 4 threads ; Vulkan = llvmpipe)

`PS5V_SHADER_BENCH=1 ps5v_unit_tests --gtest_filter=RdnaComputeVulkanTest.Throughput` (Vulkan : deuxième
lancement ; le premier comprend la traduction et la création du pipeline) :

| Shader (fils) | Interprète | Vulkan | Premier lancement Vulkan |
|---|---|---|---|
| `cs_reduce` (524 288) | 0,183 s (2,9 M fils/s) | 0,038 s (13,7 M fils/s) | 0,058 s |
| `cs_scan` (524 288) | 0,465 s (1,1 M fils/s) | 0,044 s (11,9 M fils/s) | 0,052 s |
| `cs_transpose` (262 144) | 0,037 s (7,0 M fils/s) | 0,005 s (48,9 M fils/s) | 0,015 s |
| `cs_histogram` (524 288) | 0,124 s (4,2 M fils/s) | 0,021 s (24,4 M fils/s) | 0,031 s |
| `cs_wave` (262 144, modèle vague) | 0,095 s (2,8 M fils/s) | 0,019 s (13,9 M fils/s) | 0,030 s |
| `cs_heat` (262 144) | 0,063 s (4,1 M fils/s) | 0,006 s (41,3 M fils/s) | 0,015 s |
