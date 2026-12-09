# Sous-ensemble de l'ISA RDNA 2 (gfx1030) (v0.10, calcul en v0.11, pipeline graphique en v0.12, scènes 3D en v0.13, cibles multiples en v0.14, échantillonnage en v0.15, quads et mipmaps en v0.16, échanges dans les quads en v0.17)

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
| `s[0:7]`, `s[8:15]`, `s[16:23]`, `s[24:31]` | descripteurs des textures 0 à 3. **Contenu conventionnel du projet** (pas le format réel des descripteurs RDNA 2) : mot 0 = numéro de texture, mot 1 = largeur, mot 2 = hauteur (0 × 0 : pas de texture), le reste à 0 (depuis la v0.15, mots 4 à 7 = échantillonneur de l'emplacement, §13.2) |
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
(DPP, SDWA, `v_mbcnt`, `s_wqm` ; acceptés depuis, §9 et §13), `op_sel`, `neg` / `abs` sur une instruction entière, masque de voies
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

- Shaders de pixels (v0.10), de calcul (v0.11, §9), de sommets et de pixels à export (v0.12, §10) ; ni
  wave64, ni 16 / 64 bits, ni `v_div_*`, ni mémoire par adresse (`global_*`, `flat_*`, `s_load_*`). Les
  limites propres au pipeline graphique sont au §10.8.
- Descripteurs de texture et de tampon au format du projet, pas au format réel ; échantillonnage (v0.15) sur
  un seul niveau, limites au §13.8.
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

## 10. Pipeline graphique : shaders de sommets, interpolation, exports (v0.12)

Toujours des **shaders écrits pour le projet** (`tests/rdna/gfx_*.ll`) compilés par le backend AMDGPU de
LLVM (`amdgpu_vs`, `amdgpu_ps`, avec `-amdgpu-sdwa-peephole=0`) ; aucune donnée de la PS5. Ce qui suit
décrit une **convention du projet** inspirée du matériel, pas le fonctionnement d'un pilote réel.

### 10.1 Sous-ensemble ajouté (322 instructions en tout)

| Famille | Instructions |
|---|---|
| Interpolation (VINTRP) | `v_interp_p1_f32`, `v_interp_p2_f32`, `v_interp_mov_f32` (`p10`, `p20`, `p0`), attributs 0 à 7 |
| Export (EXP) | `exp pos0`, `exp param0` à `param7` (shaders de sommets), `exp mrt0` et `exp null` (shaders de pixels), avec `done`, `vm` et les composantes `off` |

Refusés explicitement : export compressé (`compr`, demi-flottants), `pos1`–`pos3`, `mrtz`, `mrt1`–`mrt7`,
la forme VOP3 `v_interp_p1_f32_e64`, l'interpolation 16 bits (`v_interp_p1ll_f16`...) ; un shader de sommets
qui interpole, un shader de calcul ou de pixels « v0.10 » qui exporte, un shader de pixels qui exporte autre
chose que `mrt0`.

### 10.2 Convention de programme (celle du projet)

- **Shader de sommets** (`LOAD_RDNA_VS`, `0x0D`) : `s[4k:4k+3]` = descripteur du tampon k (k = 0 à 3, même
  format qu'au §9.2 : les octets d'une surface), `v0` = numéro du sommet. Il lit ses sommets par `buffer_load`
  et `s_buffer_load` (lectures seulement : ni écriture, ni LDS, ni barrière) et exporte `pos0` (x, y, z, w de
  découpage) et jusqu'à 8 paramètres de 4 flottants. Un sommet sans `pos0` : son triangle n'est pas dessiné.
- **Shader de pixels à export** (`LOAD_RDNA_PS`, `0x0E`) : `s[0:31]` = descripteurs des textures 0 à 3 et
  `s32`–`s39` = constantes (comme au §2), `s40` = masque de primitive (le shader le copie dans `m0`, que
  `v_interp_*` lit ; sa valeur n'est pas utilisée par le projet, qui sait de quel triangle vient chaque
  voie). Les registres vectoriels d'entrée suivent `SPI_PS_INPUT_ADDR`, dans l'ordre du matériel ; le
  projet accepte `PERSP_CENTER` (i, j perspectifs), `LINEAR_CENTER` (i, j linéaires), `POS_X_FLOAT` et
  `POS_Y_FLOAT` (centre du pixel : x + 0,5, y + 0,5). Les options du paquet portent ce masque (bits 31..16,
  relu par `scripts/rdna-references.py` dans `.AMDGPU.config`) et le mode flottant (bits 15..8). La couleur
  est l'export `mrt0` (4 flottants, convertis comme OUTF) ; sans export `mrt0`, le pixel reste inchangé.
- **Dessin** (`DRAW_RDNA`, `0x0F`, 20 mots) : surface cible, shader de sommets, shader de pixels, nombre de
  sommets (multiple de 3, de 3 à 300 000 : `nombre / 3` triangles, sommets 0 à nombre − 1, sans index),
  tampons 0 à 3, textures 0 à 3, 8 constantes. Refusé : étages inversés, shader de pixels qui lit plus de
  paramètres que le shader de sommets n'en exporte, tampon ou texture qui serait aussi la cible.

### 10.3 Fonctions fixes du rendu de référence (`SoftwareGpu::drawRdnaPipeline`)

1. Shaders de sommets exécutés par vagues de 32 sommets.
2. Par triangle, pour chaque sommet : `x / w`, `y / w` en flottant, fenêtre `fx = (L/2)·(x/w) + L/2`,
   `fy = (H/2)·(y/w) + H/2` (y vers le bas, sans inversion), puis **accrochage à 1/256 de pixel** (8 bits de
   sous-pixel, arrondi au plus proche pair). Triangle **non dessiné** si un sommet a `w ≤ 0`, `z` hors de
   `[0, w]` ou une coordonnée hors de [−2048, 2048) pixels : **pas de découpage** (§10.8).
3. Couverture : centre du pixel dans le triangle, règle haut-gauche (celle de la v0.8, sur la grille de
   1/256).
4. Coordonnées barycentriques en double : `λ` = fonctions d'arête / aire (entiers exacts, divisés), puis
   correction de perspective `q_k = λ_k / w_k`, `i = q_1 / Σq`, `j = q_2 / Σq`, arrondis en float ; les
   linéaires sont `λ_1`, `λ_2` arrondis en float. Les poids suivent l'ordre des sommets du dessin.
5. Shaders de pixels exécutés par vagues de 32 pixels d'un même triangle ; pas de mélange ni de profondeur :
   les pixels sont remplacés, dans l'ordre des triangles.

**Pourquoi 8 bits de sous-pixel** : avec la grille de 1/16 de la v0.8, la perspective libre donnait des
couvertures différentes de Vulkan sur llvmpipe (dont `subPixelPrecisionBits` vaut 8). Accrocher à 1/256 a
rendu la couverture identique dans toutes les scènes mesurées (§10.6). Les dessins PVG de la v0.8 gardent
leur grille de 1/16 (format 28.4).

### 10.4 Interpolation (choix du projet, non vérifié sur matériel)

`v_interp_p1_f32 D, i, attrN.c` : `D = fma(P10, i, P0)` ; `v_interp_p2_f32 D, j, attrN.c` :
`D = fma(P20, j, D)`, avec `P0` le paramètre du premier sommet, `P10 = P1 − P0` et `P20 = P2 − P0` arrondis
en float ; `v_interp_mov_f32` rend `P0`, `P10` ou `P20`. La documentation d'AMD décrit le calcul
`P0 + P10·i + P20·j` en deux instructions sans fixer ces arrondis : la forme exacte (un seul arrondi par
instruction, différences arrondies) est **un choix du projet**, appliqué à l'identique par l'interprète,
la traduction et le calcul Python.

### 10.5 Traduction en SPIR-V (`translateRdnaGraphicsToSpirv`)

llvmpipe n'a pas `VK_KHR_fragment_shader_barycentric` : le shader de pixels ne peut pas lire les paramètres
des trois sommets. La traduction s'en passe ainsi :
- le **shader de sommets Vulkan** du sommet `n` exécute le shader RDNA des **trois sommets** de son triangle
  (`3⌊n/3⌋` à `3⌊n/3⌋+2` ; depuis la v0.13, leurs numéros lus dans le tampon d'indices s'il y en a un,
  §11.4). Il sort sa propre
  position (`gl_Position`), sa coordonnée barycentrique `e_k` (vecteur unité de sa place dans le triangle),
  en `smooth` (location 0) et en `noperspective` (location 1), et les paramètres des trois sommets en `flat`
  (bits exacts, `uvec4`, locations 2 et suivantes) ;
- le **shader de pixels** prend `i`, `j` dans les composantes 1 et 2 de ces barycentriques interpolées par
  Vulkan, `gl_FragCoord` pour la position, et interprète `v_interp_*` sur les paramètres plats, comme
  l'interprète (FMA exacte en doubles si l'appareil a `shaderFloat64`).
- Pipeline : ensembles de descripteurs 0 (textures) et 1 (tampons du shader de sommets), 24 mots de
  constantes poussées (tampons du shader de sommets aux mots 16 à 23), fenêtre (0, 0, L, H), `vkCmdDraw`
  du nombre de sommets, sans attribut de sommet ; un pipeline par couple de shaders.

Les écarts restants viennent de Vulkan, pas des shaders : son rastériseur calcule ses propres
barycentriques (ordre des opérations, correction de perspective en float), donc `i`, `j` diffèrent de
quelques ulp de ceux de la référence.

### 10.6 Validation

| Vérification | Résultat (llvmpipe) |
|---|---|
| Décodage des 6 shaders graphiques (et des 13 précédents : 19 shaders, 584 instructions) | **identique** à `llvm-objdump` |
| Liste du sous-ensemble étendue (4 778 instructions, dont `v_interp_*` et `exp` aux opérandes variés) ; 29 encodages hors sous-ensemble | identique à `llvm-objdump` ; tous **refusés**, avec l'octet et la raison |
| Shaders de sommets (`gfx_vs_basic`, `gfx_vs_transform` : matrice lue par `s_buffer_load_dwordx16`) comparés à des **modèles C++ de leurs sources** | exports **identiques** (bits) |
| Images de référence (4 shaders de pixels : couleur, texture × couleur, damier linéaire avec position, bits de l'interpolation) comparées à des modèles C++ des sources, en vagues de 32 et de 1 voie | **identiques** |
| `spirv-val` sur les 6 traductions, avec et sans FMA en doubles | 12 modules valides |
| Vulkan contre référence, 4 scènes par cas (20 à 48 triangles, `PS5V_RDNA_SCENES` pour plus) : **couverture** | **identique** dans tous les cas, perspective libre comprise |
| Couleurs, grille à w = 1 (couleur, texture, damier) | **0 pixel différent** |
| Couleurs, grille en perspective (w = 0,5 à 4) | 1 pixel à ±1 (couleur), 1 pixel à ±1 (texture) |
| Couleurs, perspective libre (plan incliné, w = 1 + a·y) | 114 pixels à ±1 sur 3 936 (couleur) ; 39 pixels sur 3 630, écart max 95 (texture : un texel voisin quand `u·16` tombe près d'un entier) |
| **Écart d'interpolation** mesuré par `gfx_ps_bits` (les 4 octets du flottant interpolé écrits tels quels, comparés en ulp) | w = 1 : 4 494 pixels sur 10 236 diffèrent, **1,46 ulp** en moyenne, 13 au plus ; perspective sur la grille : 2,17 ulp en moyenne, 81 au plus ; perspective libre : 1 096 ulp en moyenne, 119 924 au plus (valeurs proches de 0, où l'ulp est minuscule) |
| Programme x86-64 **`graphics`** (6 shaders, 9 rendus 64 × 48 dont 5 images en perspective libre, 4 refus) | sortie **identique** à celle calculée indépendamment par `scripts/x86-test-outputs.py graphics` **à partir des sources LLVM IR** et des règles ci-dessus (rastériseur, barycentriques, FMA exacte en fractions) ; en interprétation et avec recompilation dynamique, statique et PIE |
| Le même en mode `compare`, rendu par rendu | grille à w = 1 : **0 pixel différent** pour les 3 rendus ; bits de l'interpolation : 1 082 pixels sur 3 072 (voulu) ; perspective libre : 4 à 22 pixels à ±1 par image ; en mode `vulkan`, les 3 premières empreintes sont celles de Python |
| Contre-épreuves | `v_interp_p1` avec `P20` au lieu de `P10` dans l'interprète → modèles, programme `graphics` et comparaisons Vulkan en échec (4 tests) ; `i` et `j` échangés dans la traduction → 2 914 pixels différents sur 3 072 (couleur, w = 1) et 2 tests en échec ; le damier, en interpolation linéaire, reste juste, comme attendu |

Les bornes (« 0 pixel », « ±1 », « 1 024 ulp au plus sur la grille ») ne sont des assertions que sur
llvmpipe ; avec un autre pilote, les tests mesurent et affichent sans juger.

Erreurs trouvées pendant la mise au point : un export écrivait un 4ᵉ opérande dans un tableau de 3 ; le
`s_buffer_load` de l'interprète pouvait écraser son propre descripteur avant de lire toutes les valeurs
(lecture désormais complète avant écriture, vrai aussi pour les shaders de calcul) ; la couverture en
perspective libre différait de Vulkan avec 4 bits de sous-pixel (§10.3) ; le programme x86 a dû éviter
`vmovlps` et `bextr`, absents de l'interprète x86-64.

### 10.7 Mesures

Une exécution du programme `graphics` en mode `compare` (Release, Xeon 2,3 GHz, llvmpipe) : référence
0,013 s, Vulkan 0,159 s dont 0,125 s de traduction en SPIR-V et de création des pipelines (6 shaders,
4 couples). Pas de mesure de débit pour l'instant.

### 10.8 Limites

- ~~Pas de découpage~~, ~~pas de dessin indexé~~, ~~ni de profondeur ni de mélange~~ : ajoutés en v0.13 (§11).
  Toujours ni bande ni éventail de triangles, ni multi-échantillonnage, ni cibles multiples.
- 8 paramètres au plus ; entrées des shaders de pixels limitées à `PERSP_CENTER`, `LINEAR_CENTER`,
  `POS_X_FLOAT`, `POS_Y_FLOAT` (ni échantillon, ni centroïde, ni `front_face`...).
- Exports compressés (demi-flottants) refusés ; un seul export de couleur (`mrt0`).
- Le shader de sommets Vulkan exécute le shader RDNA trois fois par sommet (coût triple, pas d'effet de bord
  possible : il ne fait que lire).
- Interpolation et arrondis choisis par le projet (§10.4) ; rien n'est vérifié sur un GPU RDNA 2.

## 11. Scènes 3D : découpage, indices, profondeur, mélange (v0.13)

Les mêmes shaders écrits pour le projet (`gfx_vs_transform`, `gfx_ps_colour` dans les scènes) ; ce sont les
**fonctions fixes** autour d'eux qui changent. Ce qui suit est une **convention du projet** alignée sur les
règles publiques de Vulkan, pas le fonctionnement d'un GPU AMD ou de la PS5.

### 11.1 Paquet `DRAW_RDNA_3D` (`0x10`, 24 mots)

Surface cible, surface de profondeur, shader de sommets, shader de pixels, nombre de sommets, surface
d'indices, décalage des indices (octets), état, tampons 0 à 3, textures 0 à 3, 8 constantes. Bits de l'état :
0 = indices 32 bits (sinon 16), 1 = test de profondeur, 2 = écriture de profondeur, 6..4 = comparaison (numéros
de `VkCompareOp` : jamais, <, =, ≤, >, ≠, ≥, toujours), 8 = mélange. `0xFFFFFFFF` = pas de profondeur, pas
d'indices. Refus explicites (message et octet du paquet) : bit d'état inconnu ; surface de profondeur
inexistante, d'une autre taille que la cible, ou égale à la cible, à un tampon ou à une texture ; surface de
profondeur sans test, test ou écriture sans surface ; surface d'indices inexistante ou égale à la cible ou à la
profondeur ;
décalage non aligné sur la taille d'un index ; indices au-delà de la surface ; format ou décalage d'indices
sans tampon d'indices. Une surface de profondeur contient un `float32` par pixel (4 octets, comme un pixel
RGBA8) ; on l'initialise par `CLEAR` (`0x3F800000` = 1,0).

`DRAW_RDNA` (`0x0F`) découpe aussi désormais ; ses images ne changent pas pour les scènes de la v0.12, qui
restaient entre les plans.

### 11.2 Découpage (rendu de référence, v0.13 ; complété en v0.14, §12.1)

- Plans **proche** (`z ≥ 0`) puis **lointain** (`w − z ≥ 0`), par Sutherland–Hodgman, distances en double ; un
  sommet sur le plan est dedans. Moins de 3 sommets après un plan : triangle **rejeté**.
- Point d'une arête sur le plan calculé **depuis son sommet intérieur** I vers l'extérieur O :
  `t = dI / (dI − dO)`, position `float(I + t·(O − I))`, poids barycentriques dans le triangle d'origine
  `I + t·(O − I)` en double. Ainsi deux triangles qui partagent une arête la coupent au même point, sans
  fissure (vérifié bit à bit).
- Polygone (jusqu'à 5 sommets) dessiné en **éventail** (0, k, k + 1). Chaque sous-triangle passe ensuite par
  les étapes de la v0.12 (fenêtre, accrochage à 1/256 de pixel, règle haut-gauche) ; ses barycentriques à
  correction de perspective sont composées avec les poids du découpage, puis arrondies en float pour
  `v_interp_*`.
- v0.13 : **x et y n'étaient pas découpés** (un sous-triangle qui dépassait [−2048, 2048) pixels était
  écarté). Depuis la v0.14, rejet contre les six plans du volume de vue et découpage en x et y (bande de
  garde ou plans de la vue, §12.1) ; seuls les sous-triangles à coordonnée non finie ou à `w ≤ 0` restent
  **écartés** (aucun dans les scènes du projet).
- Compteurs (`GpuReport::clipReference`, affichés par `ps5v-cli`) : triangles, entiers, découpés, triangles
  produits par le découpage, rejetés, écartés.

### 11.3 Profondeur et mélange (rendu de référence)

- Profondeur d'un sommet `zn = float(z / w)` ; au pixel, `float(λ0·zn0 + λ1·zn1 + λ2·zn2)` avec les
  barycentriques **d'écran** (sans perspective, comme Vulkan) calculées sur les positions accrochées, bornée
  à [0, 1]. Test **avant** le shader de pixels ; écriture (si test et écriture sont demandés) pour les pixels
  qui exportent `mrt0`.
- Mélange sur les **octets** : couleur `(S·A + D·(255 − A)) / 255` arrondi au plus proche (`(2n + 255) / 510`,
  jamais à mi-chemin), alpha `A + Da·(255 − A) / 255` arrondi de même : les facteurs Vulkan `SRC_ALPHA` /
  `ONE_MINUS_SRC_ALPHA` (couleur) et `ONE` / `ONE_MINUS_SRC_ALPHA` (alpha) sur une cible `R8G8B8A8_UNORM`,
  calculés exactement. Vérifié pour les 2²⁴ triplets (S, D, A).
- Dessin dans l'ordre des triangles, puis des sous-triangles, puis des pixels de chaque vague.

### 11.4 Traduction Vulkan

- **Indices** : lus par le shader de sommets dans une image de stockage (ensemble 1, binding 1 ; taille,
  décalage et largeur aux mots 24 à 26 des constantes poussées), pour les trois sommets du triangle (§10.5).
  `vkCmdDraw` reste non indexé : le shader de sommets Vulkan a besoin des trois sommets de son triangle.
- **Profondeur** : une image fantôme `D32_SFLOAT` par surface de profondeur, copiée depuis la surface
  (image couleur → tampon → aspect profondeur) avant le dessin, et en sens inverse après un dessin qui
  écrit. Passe de rendu avec attachement de profondeur ; un framebuffer par couple (cible, profondeur) ; la
  clé du pipeline comprend l'état (test, écriture, comparaison, mélange).
- **Mélange** : `SRC_ALPHA` / `ONE_MINUS_SRC_ALPHA` (couleur), `ONE` / `ONE_MINUS_SRC_ALPHA` (alpha).
- **Statistiques de découpage** : si l'appareil a `pipelineStatisticsQuery`, une requête
  `CLIPPING_INVOCATIONS` / `CLIPPING_PRIMITIVES` par dessin (lots de 256), lue à la fin de la soumission.
- En mode `compare`, une surface utilisée comme profondeur est comparée **en float** (écart en ulp et en
  valeur absolue), comptée à part des pixels de couleur.

### 11.5 Validation

| Vérification | Résultat (llvmpipe) |
|---|---|
| Découpage de 20 000 triangles aléatoires (713 entiers, 17 839 découpés jusqu'à 5 sommets, 1 448 rejetés) : propriétés | triangles entiers rendus **au bit près**, triangles hors d'un plan rejetés, sommets produits dans les deux plans, poids ≥ 0 de somme 1 et position = combinaison des sommets d'origine par ces poids |
| Arêtes partagées par deux triangles, coupées dans les deux sens | même point **au bit près** |
| Mélange : les 2²⁴ triplets (S, D, A) | **identique** à un modèle en division entière (plus proche de n / 255) |
| Comparaisons de profondeur : les 8 opérateurs, valeurs égales comprises | numérotation de `VkCompareOp` respectée |
| Scènes 3D de référence contre un modèle C++ (découpage, profondeur, mélange, 8 comparaisons, vagues de 32 et de 1 voie) | **identiques** : 424 triangles (253 entiers, 116 découpés → 174, 55 rejetés), 117 fragments cachés par le test, 617 pixels modifiés par le mélange |
| Dessin indexé (16 et 32 bits, décalages) contre la même liste développée | **identique** |
| Refus des paquets | 17 refus testés avec leur message (et 6 dans le programme `scene3d`) |
| Vulkan contre référence, 4 scènes (6 471 pixels dessinés) : couleur | 518 pixels différents, 1 de plus de 1, écart max 2 |
| **Écart de profondeur** (6 077 pixels écrits des deux côtés, 0 d'un seul côté) | contre la référence : **547 ulp en moyenne**, 14 085 au plus ; contre un modèle qui interpole la profondeur sur les positions **non accrochées** : **1,57 ulp** en moyenne, 29 au plus |
| **Triangles découpés comptés** dans le cône de vue (200 triangles : 108 entiers, 60 découpés → 94, 32 rejetés) | primitives en sortie du découpage Vulkan = celles de la référence, **200 sur 200**, triangle par triangle |
| Programme x86-64 **`scene3d`** (3 caméras, 16 triangles libres, une grille indexée 16 bits, 8 triangles transparents indexés 32 bits ; un `DRAW_RDNA` découpé ; 6 refus) | sortie **identique** à celle calculée indépendamment par `scripts/x86-test-outputs.py scene3d` à partir des sources LLVM IR et des règles ci-dessus (couleur et profondeur des 3 images, et mêmes comptes : 304 triangles, 175 entiers, 76 découpés → 118, 53 rejetés) ; interprétation et recompilation dynamique, statique et PIE ; `--jit-verify` identique |
| Le même en mode `compare` | couleur : 78 à 138 pixels à ±1 par image (sur 3 072), 0 sur les surfaces exactes ; profondeur : 1 148 à 1 316 pixels différents par image, 0,00039 au plus en valeur absolue ; Vulkan : 304 primitives à l'étage de découpage, 298 en sortie (référence : 175 + 118 = 293) |
| `spirv-val` sur les traductions (binding des indices compris) | modules valides |
| Contre-épreuves (défaut injecté, tests relancés, défaut retiré) | intersection calculée depuis le premier sommet de l'arête → test des arêtes partagées en échec ; plan proche `z + w ≥ 0` (convention OpenGL) → 7 tests en échec ; mélange tronqué → 4 tests ; `<` devenu `≤` → test des comparaisons en échec ; décalage des indices ignoré par Vulkan → 4 tests |

**Pourquoi la profondeur diffère** : llvmpipe interpole `z/w` à partir des positions **avant** accrochage à la
grille de sous-pixel, la référence à partir des positions accrochées (comme pour la couverture, §10.3). Le
modèle « positions non accrochées » retrouve Vulkan à 1,57 ulp en moyenne : l'écart vient de ce choix, pas
d'une erreur de découpage ni de comparaison. La référence garde les positions accrochées, cohérentes avec sa
couverture ; ce choix n'est pas vérifié sur un GPU RDNA 2.

**Pourquoi les comptes de Vulkan diffèrent hors du cône de vue** : Vulkan découpe aussi contre les plans x et
y (triangles hors de l'écran supprimés, triangles qui en sortent coupés), la référence seulement contre z.
Dans le cône de vue, les comptes sont identiques triangle par triangle.

Les bornes (« ±1 », « 1 sur 500 pixels », « 64 ulp au plus contre le modèle non accroché ») ne sont des
assertions que sur llvmpipe ; ailleurs, les tests mesurent et affichent.

Erreurs trouvées pendant la mise au point : la contre-épreuve de comparaison a montré que seul un test à
valeurs égales la détecte (les scènes aléatoires n'ont presque jamais deux profondeurs égales) ; celle de
l'intersection, que seul le test des arêtes partagées la voit (les images de `scene3d` ne changent pas) ; une
restauration de fichier après contre-épreuve lui avait redonné une date antérieure à la compilation, d'où
une recompilation forcée avant les mesures finales.

### 11.6 Mesures

Programme `scene3d` en mode `compare` (Release, Xeon 2,3 GHz, llvmpipe) : référence 0,0017 s, Vulkan 0,114 s
dont 0,091 s de traduction en SPIR-V et de création des pipelines (2 shaders, 4 états). Pas de mesure de débit.

### 11.7 Limites (de la v0.13 ; la v0.14 lève les trois barrées, §12)

- ~~Découpage contre z seulement (x, y : sous-triangle écarté au-delà de ±2048 pixels).~~
- Profondeur `float32` seulement, valeurs dans [0, 1] (la copie vers `D32_SFLOAT` de Vulkan les borne) ; ni
  stencil, ni décalage de profondeur, ~~ni `mrtz` (profondeur écrite par le shader)~~.
- Un seul mode de mélange (alpha source) ; ~~pas d'élimination des faces arrière~~.
- Le shader de sommets s'exécute pour chaque position de la liste, sans cache des sommets partagés (référence)
  et trois fois par sommet (Vulkan).
- Profondeur interpolée sur les positions accrochées : choix du projet (ci-dessus), non vérifié sur matériel.

## 12. Faces, bande de garde, cibles multiples, profondeur écrite par le shader (v0.14)

Objectif de l'étape : que les **comptes de primitives** du rendu de référence égalent ceux de Vulkan
**partout** (et plus seulement dans le cône de vue), et lever deux refus d'export (`mrt1`..`mrt7`, `mrtz`).
Comme au §11, ce sont des **conventions du projet** : elles suivent Vulkan et, quand Vulkan laisse le choix à
l'implémentation, **llvmpipe** (Mesa), le seul pilote disponible ici. Rien de cela n'est vérifié sur un GPU
RDNA 2 ni sur une PS5.

### 12.1 Rejet et découpage en x et y : la bande de garde

- **Rejet** : un triangle dont les trois sommets sont strictement hors d'un même plan du volume de vue
  (`x > w`, `x < −w`, `y > w`, `y < −w`, `z < 0`, `z > w`) est rejeté. Un sommet sur un plan est dedans
  (mesuré sur llvmpipe).
- **Découpage** (Sutherland–Hodgman, §11.2 pour le calcul des points) contre `z ≥ 0`, `w − z ≥ 0`, puis x et
  y : contre la **bande de garde** `2w ∓ x ≥ 0`, `2w ∓ y ≥ 0` quand le dessin n'a **pas de surface de
  profondeur et une seule cible de couleur**, sinon contre les **plans du volume de vue** `w ∓ x ≥ 0`,
  `w ∓ y ≥ 0`. Un triangle entièrement dans ces plans est dessiné entier ; le rastériseur garde les pixels de
  la surface. Polygone jusqu'à 9 sommets, dessiné en éventail.
- **Pourquoi cette règle** : sur RDNA 2, la bande de garde est choisie par le pilote (registres
  `PA_CL_GB_*`), pas par le programme ; elle ne se déduit donc pas du code PS5. Vulkan ne la fixe pas non
  plus. Le projet prend celle de llvmpipe, lue dans Mesa (`check_linear_rasterizer`,
  `lp_state_derived.c`) : `permit_linear` exige l'absence de surface de profondeur / stencil et une seule
  cible de couleur RGBA8 / BGRA8 (et un seul viewport), et `draw_set_driver_clipping` reçoit
  `guard_band_xy = permit_linear`. Avec cette règle, les comptes sont égaux (§12.6) ; sans elle (bande de
  garde toujours), ils diffèrent dès qu'il y a une profondeur. Choix de comparaison, **pas** une propriété
  du matériel.
- Écartés : un sous-triangle à coordonnée non finie, à `w ≤ 0` ou au-delà de ±8192 pixels (la bande de garde
  les garde dans [−W/2, 3W/2]) ; aucun dans les scènes du projet.

### 12.2 Élimination des faces

- **État** de `DRAW_RDNA_3D` et `DRAW_RDNA_MRT` : bit 9 = éliminer les faces avant, bit 10 = les faces
  arrière, bit 11 = face avant dans le sens horaire (sinon antihoraire, comme `VK_FRONT_FACE_*`). Les deux
  bits 9 et 10 : rien n'est dessiné. Bits ≥ 12 : refus.
- **Orientation** de chaque sous-triangle **après découpage**, sur ses coordonnées de fenêtre en float
  (avant l'accrochage à 1/256 de pixel), comme llvmpipe : `det = ex·fy − ey·fx` en `float32`, avec
  `e = v0 − v2`, `f = v1 − v2` (y vers le bas) ; antihoraire (aire Vulkan > 0) si `det < 0` ; aire nulle =
  face arrière (mesuré sur llvmpipe). Vérifié contre la formule d'aire de Vulkan (en double) sur 100 000
  triangles et pour les rotations des sommets.
- Les sous-triangles éliminés sont comptés (`éliminés`, rapport et `ps5v-cli`).
- **Compte de llvmpipe** (mesuré) : `CLIPPING_PRIMITIVES` compte les sous-triangles éliminés si **aucun
  sommet du dessin** n'est hors du volume de vue (comparaisons strictes) et ne les compte pas sinon ; les
  tests appliquent cette règle pour comparer (le compte de la référence ne change pas).

### 12.3 Paquet `DRAW_RDNA_MRT` (`0x11`, 31 mots)

Cibles 0 à 7, surface de profondeur, shader de sommets, shader de pixels, nombre de sommets, surface
d'indices, décalage des indices, état, tampons 0 à 3, textures 0 à 3, 8 constantes ; `0xFFFFFFFF` = cible non
liée. Le reste comme `DRAW_RDNA_3D` (§11.1). La cible k reçoit l'export `mrtk` du shader de pixels ; les
exports vers des cibles non liées sont ignorés. Refus explicites (en plus de ceux de `DRAW_RDNA_3D`) : aucune
cible ; surface d'une cible inexistante ; même surface pour deux cibles ; cibles de tailles différentes ;
surface de profondeur égale à une cible ; **cible liée que le shader n'exporte pas** (un attachement sans
sortie serait indéfini en Vulkan). 11 cas de refus testés avec leur message, 5 dans le programme `gbuffer`.

### 12.4 Profondeur écrite par le shader (`mrtz`)

- `exp mrtz` avec le seul canal x (les autres canaux, stencil et masque d'échantillons, restent refusés par
  le décodeur).
- Si le shader de pixels exporte `mrtz`, le **test de profondeur a lieu après lui**, sur la valeur exportée :
  **NaN → 0**, puis bornée à **[0, 1]** ; une voie qui n'a pas exporté `mrtz` garde la profondeur
  interpolée. Vulkan : `FragDepth = NClamp(valeur, 0, 1)` (NaN → 0 aussi) et mode `DepthReplacing`. Le
  traitement du NaN est un choix du projet (comportement de RDNA 2 non vérifié).
- `gfx_ps_gbuffer` (écrit pour le projet) : `mrt0` = couleur, `mrt1` = (u, v, 0, 1), `mrt2` = (1 − rvb, a),
  `mrtz = 1,5·u − 0,25` (de −0,25 à 1,25 : bornée des deux côtés) et **NaN là où alpha < 0,75**. Alpha est le
  même aux trois sommets des triangles concernés, donc exact une fois interpolé : référence et Vulkan
  s'accordent sur les pixels NaN (un seuil sur u ou v, essayé d'abord, donnait des pixels de frontière
  tranchés différemment, jusqu'à 0,36 d'écart de profondeur). `gfx_ps_mrt8` exporte les 8 cibles (canaux
  tournés de k mod 4, complémentés pour k ≥ 4).

### 12.5 Traduction Vulkan

- Une sortie par cible exportée (`Location k` = `mrtk`), `FragDepth` pour `mrtz`.
- Passe de rendu par masque de cibles (et profondeur) : attachement k = location k, `VK_ATTACHMENT_UNUSED`
  pour les trous jusqu'à la plus haute ; profondeur en dernier ; un framebuffer par (cibles, profondeur) ; un
  état de mélange par attachement (le même pour toutes les cibles).
- `cullMode` et `frontFace` depuis l'état ; ils entrent dans la clé du pipeline avec le masque des cibles.
- Rien n'est transmis pour la bande de garde : Vulkan découpe lui-même ; la référence imite le choix de
  llvmpipe (§12.1).

### 12.6 Validation

| Vérification | Résultat (llvmpipe) |
|---|---|
| Découpage de 20 000 triangles aléatoires autour du volume de vue | bande de garde : 3 769 entiers, 14 953 découpés (jusqu'à 8 sommets), 1 274 rejetés ; plans de la vue : 818 entiers, 17 456 découpés (jusqu'à 9 sommets), 1 274 rejetés ; triangles entiers au bit près, sommets produits dans les plans, poids cohérents |
| Orientation : 100 000 triangles | signe de l'aire Vulkan (double) dès que \|aire\| > 1, invariance par rotation, inversion par échange |
| Scènes 3D, référence contre le modèle C++ (424 triangles) | **identiques** : 217 entiers, 126 découpés → 199, 81 rejetés (la v0.13 en rejetait 55 et n'en découpait que contre z) |
| Cubes fermés (576 triangles), les quatre modes d'élimination | **identiques** au modèle ; 325 sous-triangles éliminés en faces arrière, 204 en faces avant |
| Cibles multiples et `mrtz`, référence contre le modèle (8 cibles par dessin) | **identiques** : 294 912 pixels comparés, 85 896 écrits ; 652 profondeurs NaN et 538 hors de [0, 1] passées par le pipeline |
| **Comptes de primitives partout** (1 998 triangles autour du volume de vue, derrière la caméra, hors de la bande de garde ; un par un et par lots) | primitives en sortie du découpage Vulkan = référence : **466 dessins sur 466** sans élimination, **495 sur 495** avec (règle de llvmpipe, §12.2) |
| Cubes avec élimination, Vulkan contre référence (22 116 pixels) | 142 pixels différents ; 3 de plus de 1 (écart 82), **tous expliqués** par la profondeur des positions non accrochées (§11.5 : deux faces qui se croisent, le test tranche autrement) ; comptes égaux 12 sur 12 |
| Vulkan, 8 cibles avec profondeur (36 776 pixels, toutes cibles) | 3 694 différents, 2 de plus de 1, écart max 2 ; profondeur 0,00031 au plus |
| Vulkan, G-buffer et `mrtz` (12 851 pixels) | 690 différents, 2 de plus de 1, écart max 2 ; profondeur 0,0051 au plus (1,5 fois l'écart de u interpolé) ; 0 pixel écrit d'un seul côté |
| Vulkan, cibles 1, 2, 5, 7 sans profondeur ; cubes en 8 cibles avec élimination | écart max 1 ; comptes égaux 6 sur 6 dans chaque cas |
| Refus de `DRAW_RDNA_MRT` | 11 cas testés avec leur message |
| Programme x86-64 **`gbuffer`** (12 parallélépipèdes, un G-buffer de 3 cibles avec `mrtz`, 8 cibles, une cible sans profondeur en faces arrière puis faces avant horaires, un G-buffer sans `mrt2` ; 5 refus) | sortie **identique** au calcul indépendant de `scripts/x86-test-outputs.py gbuffer` (toutes les cibles et la profondeur ; 720 triangles : 188 entiers, 191 découpés → 341, 341 rejetés, 298 éliminés ; 3 955 profondeurs NaN et 367 hors de [0, 1]) ; interprétation et recompilation dynamique, statique et PIE |
| Le même en mode `compare` | couleur : 36 à 112 pixels à ±1 par dessin ; profondeur 0,00029 au plus ; Vulkan : 720 primitives entrées, **231 sorties = 188 + 341 − 298** |
| `scene3d` (v0.13) en mode `compare` | Vulkan : 298 primitives sorties = 137 entiers + 161 issus du découpage de la référence (en v0.13 : 293 contre 298) |
| `graphics` (v0.12), image « perspective libre » | change : des triangles au-delà de la bande de garde sont maintenant découpés ; recalculée par le script Python |
| `spirv-val` sur les deux nouveaux shaders | modules valides ; décodage identique à `llvm-objdump` (633 instructions des 21 shaders) |
| **Contre-épreuves** (défaut injecté, tests relancés, défaut retiré) | sens des faces inversé → 8 tests en échec ; bande de garde sans regarder le nombre de cibles → 2 ; cibles 1 et 2 échangées (référence) → 4 ; test de profondeur avant le shader malgré `mrtz` → 4 ; `mrtz` non bornée → 4 ; NaN → 1 au lieu de 0 → 4 ; `FragDepth` sans `NClamp` (Vulkan) → 2 ; locations 1 et 2 échangées (Vulkan) → 2 |

Les bornes (« écart max 3 », « 1 pixel sur 500 », « profondeur 0,008 ») ne sont des assertions que sur
llvmpipe ; ailleurs, les tests mesurent et affichent.

Erreurs trouvées pendant la mise au point : avec un test de profondeur, les comptes différaient tant que la
référence gardait la bande de garde (d'où la règle de Mesa, §12.1) ; les cubes montraient un écart de 82 à
l'intersection de deux faces, expliqué par la profondeur non accrochée ; la première version de
`gfx_ps_gbuffer` (`mrtz = 0,25 + 0,5·u`) restait dans [0, 1] et n'exportait jamais NaN : aucun test ne
pouvait voir un défaut du bornage ou du NaN (constaté en préparant les contre-épreuves), d'où le shader actuel ; l'interprète x86-64 n'a pas `bt`, que Clang produisait pour
des masques de bits dans `gbuffer.c` (remplacés par des tableaux).

### 12.7 Débit du rendu de référence

`Rdna3dTest.ReferenceThroughput` (`PS5V_SHADER_BENCH=1`, sinon ignoré) : Release, Xeon 2,3 GHz ; le rendu de
référence de la v0.14 s'exécute sur **un seul thread** (par tuiles et sur plusieurs threads depuis la v0.15 :
§13.7, où ces dessins sont mesurés de nouveau). Scènes des tests (grille de 24 × 24 sommets, 400 triangles libres,
200 transparents ; 60 cubes), cibles et profondeur remises à zéro avant chaque dessin (hors mesure). Vulkan =
llvmpipe (LLVM 20, 256 bits), second dessin (pipeline déjà créé).

| Dessin, 1280 × 720 | Triangles | Pixels ombrés | Référence | Pixels/s | llvmpipe |
|---|---|---|---|---|---|
| couleur, profondeur | 1 458 | 1 338 085 | 217 ms | 6,2 M | 13 ms |
| couleur sans profondeur | 1 458 | 2 482 506 | 396 ms | 6,3 M | 16 ms |
| texture × couleur, profondeur | 1 458 | 1 338 085 | 355 ms | 3,8 M | 29 ms |
| transparents (mélange) | 200 | 1 228 727 | 166 ms | 7,4 M | 10 ms |
| cubes, faces arrière éliminées | 720 | 2 018 977 | 363 ms | 5,6 M | 16 ms |
| G-buffer (3 cibles, `mrtz`) | 1 458 | 2 482 508 | 654 ms | 3,8 M | 31 ms |
| 8 cibles | 1 458 | 1 338 085 | 374 ms | 3,6 M | 35 ms |

En 64 × 48, les mêmes dessins prennent 1 à 4 ms (0,2 à 0,6 million de triangles/s, 1,4 à 3,9 millions de
pixels/s) : le coût par triangle (shader de sommets pour chaque position de la liste, découpage, vagues de
pixels formées par sous-triangle, que les petits triangles ne remplissent pas) domine. **Profil** (callgrind, instructions exécutées sur ce
test, surtout les dessins 1280 × 720) : **71 %** dans l'interprétation des shaders de pixels, 7 % dans le
calcul des barycentriques et de la profondeur par pixel, 1 % dans les shaders de sommets, le reste dans la
rastérisation, les conversions et les écritures. llvmpipe est 11 à 24 fois plus rapide ici : il compile les
shaders en code natif et rastérise sur plusieurs threads. Ces chiffres dépendent de la machine ; ils
décrivent le rendu de référence, **pas** les performances d'un jeu.

### 12.8 Limites

- Bande de garde copiée de llvmpipe pour comparer, pas celle du matériel ; sur un autre pilote Vulkan les
  comptes sont mesurés, pas exigés.
- `mrtz` : profondeur seule (ni stencil, ni masque d'échantillons) ; NaN → 0 est un choix du projet.
- Toute cible liée doit être exportée ; format RGBA8 seulement, un même mélange pour toutes les cibles, pas
  de masque d'écriture par cible, pas de multi-échantillonnage.
- ~~Rendu de référence sur un thread~~, shaders interprétés ; ~~vagues de pixels par sous-triangle~~ (levées
  en v0.15, §13).


## 13. Rendu de référence par tuiles et échantillonnage des textures (v0.15)

Deux objectifs : un rendu de référence **plus rapide sans changer un seul bit** des images, et
**`image_sample`**, refusé jusqu'ici. Comme aux §11 et §12, ce sont des **conventions du projet**, comparées à
Vulkan sur **llvmpipe** (le seul pilote disponible ici) ; rien n'est vérifié sur un GPU RDNA 2 ni sur une PS5,
et les shaders sont toujours écrits pour le projet et compilés par LLVM.

### 13.1 Rendu par tuiles (`SoftwareGpu::drawRdnaPipeline`)

1. **Première passe, dans l'ordre, sur un thread** : shader de sommets, rejet et découpage (§12.1),
   orientation et élimination des faces (§12.2), passage en pixels et accrochage à 1/256 de pixel. Les
   compteurs de découpage sont donc ceux de la v0.14.
2. **Répartition** : chaque sous-triangle est rangé dans les tuiles carrées (côté `T` pixels, 64 par défaut,
   8 à 1024) que touche sa boîte englobante en pixels (conservatrice : un pixel de trop ne change rien, un de
   moins serait une erreur ; la contre-épreuve T2 le montre).
3. **Tuiles** : chacune est dessinée par l'un des `N` threads hôtes (par défaut les threads matériels de
   l'hôte, au plus 8 ; `SoftwareGpu::setRdnaThreads`, 1 à 64), qui prend la tuile suivante libre. Dans une
   tuile, les sous-triangles sont traités **dans l'ordre du dessin**, réduits aux pixels de la tuile.
4. **Vagues regroupées** : une tuile range dans une même vague les fragments de sous-triangles consécutifs
   (après le test de profondeur précoce) **tant qu'aucun pixel ne revient** ; quand un pixel déjà en attente
   revient, ou que la vague est pleine, elle exécute le shader et écrit ce qu'elle a, dans l'ordre, puis
   continue. Chaque pixel voit donc la même suite de tests de profondeur, de mélanges et d'écritures que si les
   sous-triangles étaient dessinés l'un après l'autre : les cibles, la profondeur et les compteurs **ne
   dépendent ni du nombre de threads ni de la taille des tuiles**.
5. Seule la **composition des vagues** change. Aucune instruction permise dans un shader de pixels ne la voit,
   sauf `v_readfirstlane` (sur un GPU non plus, elle n'est pas fixée) et le **mode quad entier** :
   `s_wqm_b32` active les groupes de 4 voies consécutives, qui ne sont pas des quads 2 × 2 dans la référence
   de la v0.15. Les voies ajoutées n'exportent rien et le niveau de détail est ignoré (§13.3) ; elles ne
   changent donc aucune image. **v0.16** : les vagues sont faites de quads 2 × 2, avec des voies auxiliaires,
   et le niveau de détail compte (§15).
6. **Erreurs** : une vague arrêtée (boucle sans fin : 2²² instructions) arrête sa tuile ; les autres tuiles vont
   jusqu'au bout, puis l'erreur de la première tuile (dans l'ordre des lignes) est signalée.
7. **Tampons gardés** : les tableaux du dessin (sommets ombrés, triangles et sous-triangles retenus, listes des
   tuiles, fragments et sorties de chaque thread) restent alloués d'un dessin à l'autre. Alloués à chaque
   dessin, ils grandissaient dans de la mémoire neuve (défauts de page) : la v0.15 était alors **jusqu'à 1,47 ×
   plus lente que la v0.14** en 64 × 48 pour presque le même nombre d'instructions (callgrind, ramené au même
   nombre de dessins : 1,08 G contre 1,07 G).
8. Avec des tuiles de 64 pixels, une cible de 64 × 48 n'a **qu'une tuile** : un seul thread dessine, quel que
   soit `N` (§13.7).

Mesuré par `ps5v-cli` ou par les tests : `SoftwareGpu::rdnaPixelWaves()` (vagues exécutées) et
`rdnaFragments()` (fragments ombrés).

### 13.2 Échantillonneur et mots de texture

- **Paquets** `DRAW_RDNA`, `DRAW_RDNA_3D`, `DRAW_RDNA_MRT` : le mot de texture k porte, en plus du numéro de
  surface (bits 7..0), **l'échantillonneur de l'emplacement k** : bit 8 = filtre bilinéaire (sinon au plus
  proche), bits 10..9 = adressage de u, bits 12..11 = adressage de v (0 répétition, 1 bord, 2 miroir, comme
  `VkSamplerAddressMode` ; **3 refusé**). Bits 31..13 non nuls : refus. `0xFFFFFFFF` : pas de texture
  (échantillonneur 0). Un mot de la v0.14 (numéro seul) reste valable : au plus proche, en répétition.
- **Descripteurs** (convention du projet, §2) : `s[8k:8k+7]` = numéro de texture, largeur, hauteur, 0 (mots 0
  à 3) puis l'échantillonneur de l'emplacement k (mots 4 à 7 : filtre, adressage de u, adressage de v, 0).
  `image_sample` lit la ressource `s[8k:8k+7]` et l'échantillonneur `s[8j+4:8j+7]` : un programme peut lire
  l'échantillonneur d'un autre emplacement que celui de sa texture, et celui d'un emplacement sans texture
  (testé avec les emplacements 1 et 3).
- **Vérifications au chargement** : `image_sample*` et `s_wqm_b32` seulement dans un shader de pixels à
  export ; ressource à `s[8k]`, échantillonneur à `s[8k+4]` (k = 0 à 3) ; les registres lus comme ressource
  ou échantillonneur ne sont **jamais écrits** par le programme (SOP1, SOP2, SOPK, SMEM, `v_readlane`,
  `v_readfirstlane`, comparaisons `_e64`, retenues VOP3B et `v_*_co_ci_u32`). Raison : dans Vulkan,
  l'échantillonneur est fixé à la création du pipeline ; un descripteur calculé par le shader ne se traduit
  pas. Les autres registres peuvent être écrits (`gfx_ps_sample` écrit `s9`, mot 1 du descripteur 1, qu'il
  ne lit pas).

### 13.3 Définition de l'échantillonnage (référence)

Pour une texture de L × H texels (RGBA8, texel `c / 255` comme `image_load`) et des coordonnées normalisées
(s, t) :

1. `u = s·L`, `v = t·H` en `float32` ; une valeur non finie (infinie, NaN) devient 0, puis bornée à ±2³⁰.
2. **Au plus proche** : texel `(⌊u⌋, ⌊v⌋)`.
3. **Bilinéaire** : `a = u − 0,5`, `b = v − 0,5`, `i₀ = ⌊a⌋`, `j₀ = ⌊b⌋`, `α = a − ⌊a⌋`, `β = b − ⌊b⌋` ;
   `(1 − α)(1 − β)·T₀₀ + α(1 − β)·T₁₀ + (1 − α)β·T₀₁ + αβ·T₁₁`, en float, **dans cet ordre**, sans
   multiplication-addition fusionnée.
4. Chaque indice de texel est **adressé** : répétition `i mod L` ; bord `clamp(i, 0, L − 1)` ; miroir
   `m = (i mod 2L) − L`, texel `L − 1 − (m ≥ 0 ? m : −1 − m)` (formule de `VkSamplerAddressMode`, appliquée à
   l'indice entier).
5. Un seul niveau (v0.15 ; plusieurs niveaux en v0.16, §15.3) : le **niveau de détail est ignoré** (`image_sample` : implicite, `image_sample_l` :
   donné, `image_sample_lz` : 0) ; une texture de taille 0 donne 0. `dmask` choisit les composantes écrites ;
   les adresses peuvent être non contiguës (encodage NSA, que LLVM choisit pour l'`image_sample_l` de
   `gfx_ps_sample_uv`).

Refusés explicitement par le décodeur : `image_sample_c` (comparaison de profondeur), `_d` (dérivées
données), `_b` (biais, accepté depuis la v0.16 : §15), `image_gather4`, `unorm`, les tableaux et autres dimensions, `r128`, `tfe`, `lwe`,
`a16`, `d16`, `s_wqm_b64`.

### 13.4 Traduction Vulkan

- Un `VkSampler` par état (32 au plus, créés à la demande) : `magFilter = minFilter` linéaire ou au plus
  proche, adressages u et v, `mipmapMode` au plus proche, `minLod = maxLod = 0`, coordonnées normalisées
  (v0.15 ; niveaux et LOD de Vulkan en v0.16 : §15.4).
- Ensemble 0, liaisons 4 à 7 : l'échantillonneur de chaque emplacement (même sans texture) ; le shader
  combine la texture `k` et l'échantillonneur `j` du programme (`OpSampledImage`) et lit par
  `OpImageSampleExplicitLod` au niveau 0 (le niveau calculé par `image_sample` ne change rien avec un seul
  niveau). Pas de texture : 0, comme la référence.
- `s_wqm_b32` : même formule sur la valeur (chaque groupe de 4 bits non nul devient `0xF`, SCC = résultat
  ≠ 0) ; Vulkan exécute lui-même les invocations auxiliaires des dérivées.

### 13.5 Écart avec l'échantillonneur de llvmpipe (mesuré)

Image 64 × 48 couvrant la cible, 18 états (2 filtres × 3 × 3 adressages), deux textures de bruit (13 × 10 et
16 × 8) :

| Jeu de coordonnées | Au plus proche (9 adressages) | Bilinéaire (9 adressages) |
|---|---|---|
| agrandie (de −0,75 à 1,75) | **0** pixel différent sur 27 648 | 4 341 différents, écart max **1** |
| réduite (7 périodes) | **0** | 3 584 différents, écart max **1** |
| centres des texels | **0** | **0** |
| bords exacts des texels | 7 722 différents, **tous en répétition miroir** (écart jusqu'à 252) | 11 413 différents, écart max **1** |
| au-delà de 2³⁰ texels, NaN | non comparés : indéfini dans Vulkan | non comparés |

- **Bilinéaire** : ±1 sur 17,5 % des pixels (19 338 sur 110 592), jamais plus. La référence calcule les poids
  en float ; cause supposée de l'écart, non vérifiée dans le code de Mesa : des poids en virgule fixe dans
  llvmpipe pour les textures 8 bits.
- **Au plus proche en miroir, exactement sur un bord de texel** : llvmpipe réfléchit la **coordonnée** avant
  de prendre la partie entière, la référence réfléchit l'**indice** (formule de Vulkan). Sur un bord, les deux
  tombent sur deux texels voisins : u = 17 sur 16 texels donne 15 pour llvmpipe et 14 pour la référence ;
  u = −8, 8 contre 7. 7 722 pixels sur les 15 360 des 5 états concernés, **0** ailleurs (y compris en
  répétition et au bord sur ces mêmes coordonnées). La spécification Vulkan laisse cette précision à
  l'implémentation ; le projet garde la formule entière, indépendante de l'arrondi du flottant.
- **Coordonnées interpolées** (`gfx_ps_sample_uv`, 40 triangles en perspective, 18 paires d'états) :
  6 845 pixels sur 55 296 à ±1, aucun au-delà.
- Les assertions (0 au plus proche hors des bords en miroir, ≤ 1 en bilinéaire) ne valent que pour
  llvmpipe ; ailleurs, les tests mesurent et affichent.

### 13.6 Validation

| Vérification | Résultat |
|---|---|
| **Tuiles** : 10 dessins (couleur et transparents, texture, textures échantillonnées, sans profondeur, cubes en faces arrière puis avant, G-buffer avec `mrtz`, 8 cibles, cibles 1, 2, 5, 7) × 10 réglages (1 à 8 threads, tuiles de 8, 16, 37, 64, 1024, vagues de 7 ou 32 voies, regroupées ou par sous-triangle) contre la définition d'avant (un thread, une tuile, vagues d'une voie) | **100 images identiques** au bit près : toutes les cibles, la profondeur, les compteurs de découpage, les fragments ombrés |
| Erreur dans une vague (boucle sans fin), 1, 3, 4 threads, tuiles de 16, 37, 1024 | erreur signalée dans tous les cas, rien d'écrit, dessin suivant identique |
| Référence contre un modèle C++ indépendant de l'échantillonnage (`RdnaSampleTest`) | **144 images identiques** (18 états × 6 jeux de coordonnées, dont non finies et NaN, échantillonneurs des emplacements 1 et 3) ; `image_sample_l` et `_lz` (NSA, LOD 0, 2,5, −1) : **54 images identiques** |
| Paquets : 18 états par `upload` / `DRAW_RDNA` / `download` | identiques au modèle ; adressage 3 en u et en v, bits 13 et 31, programme d'échantillonnage en shader de sommets : refusés avec leur message |
| Refus au chargement | 14 refus avec leur message (échantillonnage ou `s_wqm_b32` dans des shaders de sommets, de calcul, de pixels v0.10 ; ressource ou échantillonneur mal placés ; registres lus écrits par SOP1, `v_readfirstlane`, retenue VOP3B dans s0) et 2 cas acceptés (registre non lu écrit, retenue sans échantillonnage) |
| `s_wqm_b32` seul (programme assemblé par `llvm-mc`), 10 valeurs | résultat et SCC justes, référence et Vulkan |
| Programme x86-64 **`sampling`** (18 états × 5 jeux de coordonnées, triangles en perspective avec deux textures et deux échantillonneurs, 4 refus) | sortie **identique** au calcul indépendant de `scripts/x86-test-outputs.py sampling` ; interprétation et recompilation dynamique, statique et PIE ; contre Vulkan : 0 au plus proche hors des bords en miroir, ±1 en bilinéaire, 426 pixels à ±1 sur les triangles en perspective |
| Décodage | `image_sample`, `_l`, `_lz` (NSA compris) et `s_wqm_b32` identiques à `llvm-objdump` : liste du sous-ensemble (4 961 instructions) et 23 shaders (669 instructions) ; `spirv-val` valide les deux nouveaux shaders |
| **Contre-épreuves** (défaut injecté, tests relancés, défaut retiré) | **21 sur 21 détectées** : tuiles — pas de vidage quand un pixel revient (9 tests en échec), boîte trop étroite d'un pixel (3), test de profondeur avant le vidage (9), sous-triangles en ordre inverse (16), fragments d'une seule tuile comptés (1), erreur de tuile ignorée (1) ; échantillonnage — somme bilinéaire dans un autre ordre (4), arrondi au lieu de ⌊⌋ (6), miroir décalé (6), bord à L au lieu de L − 1 (6), non fini gardé (3), poids β = α (6), descripteur écrit non vérifié (3), retenue VOP3B oubliée (1), échantillonneur des emplacements vides ignoré (2), adressage 3 accepté (3), bits 13+ acceptés (3), adressages u et v échangés dans Vulkan (2), échantillonneur de l'emplacement de la texture dans Vulkan (1), échantillonnage accepté en shader de sommets (1), `s_wqm_b32` sans effet (1) |

Erreurs trouvées pendant la mise au point : la vérification des registres écrits oubliait la retenue des
instructions VOP3B (`v_add_co_u32` peut l'écrire dans s0) ; la référence et Vulkan ignoraient
l'échantillonneur d'un emplacement sans texture, qu'un programme peut lire ; l'assertion « au plus proche
identique » échouait sur 7 722 pixels, d'où l'étude du miroir de llvmpipe (§13.5) ; `s_wqm_b32` rendu sans
effet n'était vu par aucun test (les voies ajoutées n'exportent rien), d'où le test de l'instruction seule ;
l'interprète x86-64 n'a pas `bextr`, que Clang produisait dans `sampling.c` (fonction de hachage gardée hors
ligne) ; la première mesure de débit montrait la v0.15 plus lente que la v0.14 en 64 × 48 (jusqu'à 1,47 ×) :
callgrind donnait le même nombre d'instructions, le temps partait dans les tableaux réalloués à chaque dessin,
désormais gardés (§13.1, point 7).

### 13.7 Débit

`Rdna3dTest.ReferenceThroughput` (`PS5V_SHADER_BENCH=1`, compilation Release) : les dessins de la v0.14 et
deux textures échantillonnées (`gfx_ps_sample_uv` : bilinéaire, miroir en u et répétition en v ; au plus
proche, bord en u et miroir en v), sur une cible
de 64 × 48 et de 1280 × 720, dans 5 réglages : un thread avec les vagues de chaque sous-triangle à part (comme
avant la v0.15), puis 1 à 4 threads avec les vagues regroupées (tuiles de 64 pixels). La machine de mesure
(Xeon à 2,1 GHz, **4 threads matériels**, machine virtuelle partagée) est bruitée : chaque réglage garde son
**meilleur dessin sur 3 tours entrelacés** (au moins 0,3 s et un dessin par tour), et le tableau donne le
meilleur de **3 passes**, alternées avec 3 passes du binaire de la v0.14 (commit `06327e7`, même méthode
appliquée à sa mesure). D'une passe à l'autre, un même temps varie encore de 31 % au plus. llvmpipe : meilleur
de 3 dessins après un premier (qui crée le pipeline), attente de la fin comprise.

**64 × 48** (meilleur temps par dessin, en ms)

| Dessin | Triangles | Pixels ombrés | v0.14 | v0.15, 1 thread, vagues par sous-triangle | 1 thread | 2 threads | 3 threads | 4 threads | 4 threads / 1 thread | v0.14 / v0.15 4 threads | llvmpipe |
|---|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|
| couleur, profondeur | 1 458 | 4 443 | 2,45 | 2,61 | 2,45 | 2,45 | 2,44 | 2,38 | ×1,03 | ×1,03 | 2,9 |
| couleur sans profondeur | 1 458 | 8 292 | 2,99 | 3,15 | 2,93 | 2,92 | 2,92 | 2,90 | ×1,01 | ×1,03 | 2,7 |
| texture × couleur, profondeur | 1 458 | 4 443 | 3,12 | 3,29 | 2,91 | 2,89 | 2,89 | 2,91 | ×1,00 | ×1,07 | 3,5 |
| transparents (mélange) | 200 | 4 109 | 0,87 | 0,90 | 0,85 | 0,85 | 0,85 | 0,85 | ×1,00 | ×1,02 | 0,7 |
| cubes, faces arrière éliminées | 720 | 6 722 | 1,89 | 1,89 | 1,85 | 1,85 | 1,84 | 1,85 | ×1,00 | ×1,02 | 1,4 |
| G-buffer (3 cibles, `mrtz`) | 1 458 | 8 292 | 4,78 | 5,07 | 4,29 | 4,33 | 4,30 | 4,27 | ×1,00 | ×1,12 | 3,4 |
| 8 cibles | 1 458 | 4 443 | 3,24 | 3,19 | 3,04 | 2,98 | 2,98 | 3,01 | ×1,01 | ×1,08 | 3,8 |
| 2 textures échantillonnées | 1 458 | 4 443 | — | 3,63 | 3,28 | 3,28 | 3,26 | 3,25 | ×1,01 | — | 3,4 |


**1280 × 720** (meilleur temps par dessin, en ms)

| Dessin | Triangles | Pixels ombrés | v0.14 | v0.15, 1 thread, vagues par sous-triangle | 1 thread | 2 threads | 3 threads | 4 threads | 4 threads / 1 thread | v0.14 / v0.15 4 threads | llvmpipe |
|---|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|
| couleur, profondeur | 1 458 | 1 338 085 | 251 | 222 | 223 | 123 | 82 | 65 | ×3,41 | ×3,84 | 15,7 |
| couleur sans profondeur | 1 458 | 2 482 506 | 447 | 374 | 380 | 206 | 131 | 105 | ×3,61 | ×4,25 | 16,5 |
| texture × couleur, profondeur | 1 458 | 1 338 085 | 384 | 358 | 368 | 186 | 121 | 92 | ×3,98 | ×4,15 | 29,3 |
| transparents (mélange) | 200 | 1 228 727 | 221 | 198 | 188 | 101 | 70 | 53 | ×3,52 | ×4,16 | 10,7 |
| cubes, faces arrière éliminées | 720 | 2 018 977 | 432 | 336 | 337 | 172 | 122 | 94 | ×3,59 | ×4,60 | 18,0 |
| G-buffer (3 cibles, `mrtz`) | 1 458 | 2 482 508 | 789 | 813 | 743 | 383 | 259 | 204 | ×3,64 | ×3,87 | 34,8 |
| 8 cibles | 1 458 | 1 338 085 | 445 | 439 | 404 | 214 | 146 | 120 | ×3,38 | ×3,72 | 43,1 |
| 2 textures échantillonnées | 1 458 | 1 338 085 | — | 447 | 443 | 229 | 156 | 118 | ×3,74 | — | 22,5 |

- **1 à 4 threads, 1280 × 720 : ×3,38 à ×3,98** (240 tuiles pour 4 threads). Sur 4 threads matériels, l'écart à
  ×4 vient de la première passe, qui reste sur un thread, et de l'équilibre entre les tuiles.
- **64 × 48 : ×1,00 à ×1,03**, c'est-à-dire rien : la cible n'a qu'une tuile de 64 pixels, un seul thread
  dessine (§13.1, point 8).
- **Avant et après** : la v0.15 sur 4 threads dessine **×3,72 à ×4,60** plus vite que la v0.14 en 1280 × 720, et
  ×1,02 à ×1,12 en 64 × 48. Sur un thread, elle est aussi rapide ou un peu plus rapide (×1,00 à ×1,11 en
  64 × 48, ×1,04 à ×1,28 en 1280 × 720, dans le bruit de la machine pour une part).
- **Vagues regroupées** : 23 à 31 fragments par vague en 64 × 48 au lieu de 8,6 à 22 (31,5 à 31,9 au lieu de
  31,0 à 31,7 en 1280 × 720, où les triangles remplissent déjà les vagues) ; gain sur un thread ×1,02 à ×1,18 en
  64 × 48, nul en 1280 × 720 (×0,97 à ×1,09).
- llvmpipe reste **2,8 à 6,4 fois plus rapide** que la référence sur 4 threads en 1280 × 720 ; en 64 × 48, les
  deux sont du même ordre (0,7 à 3,8 ms contre 0,85 à 4,3 ms).

### 13.8 Limites

- Un seul niveau de texture : ni mipmaps, ni filtrage anisotrope, ni comparaison de profondeur, ni biais, ni
  dérivées données ; textures RGBA8 2D seulement. **v0.16** : mipmaps et biais (§15) ; **v0.17** : dérivées
  données (`image_sample_d`, §16) ; le reste demeure.
- Au plus proche en miroir sur les bords exacts des texels : la référence diffère de llvmpipe (§13.5) ;
  bilinéaire à ±1 (poids en virgule fixe de llvmpipe).
- Échantillonneur fixé par le dessin (pas de descripteur calculé par le shader) ; descripteurs au format du
  projet.
- Le rendu par tuiles n'accélère que les grandes cibles : en 64 × 48, avec des tuiles de 64 pixels, il n'y a
  qu'une tuile, donc un seul thread (des tuiles plus petites n'ont pas été mesurées) ; la première passe
  (sommets, découpage, faces) reste sur un thread à toutes les tailles (§13.7).

## 14. Interprète pré-décodé (v0.16)

En v0.14, le profil du test de débit plaçait 71 % des instructions exécutées dans l'interprétation des
shaders de pixels (§12.7). La v0.16 **pré-décode au chargement** les instructions vectorielles les plus
fréquentes ; les images ne changent pas d'un bit. Rien de ce qui suit ne dépend du matériel : c'est une
optimisation de l'interprète du projet.

### 14.1 Pré-décodage (`RdnaProgram::fast`, `RdnaInterpreter.cpp`)

- Au chargement, chaque instruction reçoit une `RdnaFastOp` : son genre, ses sources résolues une fois pour
  toutes (ligne de VGPR, registre de l'espace scalaire lu à l'exécution, ou constante : littéral et constantes
  en ligne), ses modificateurs (`abs`, `neg`, `clamp`, `omod`), la condition d'une comparaison et sa
  destination.
- **Instructions pré-décodées** (sans DPP ; VOP1, VOP2, VOP3, VOPC, VINTRP) : `v_mov_b32`, `v_cndmask_b32` ;
  en f32 `v_add`, `v_sub`, `v_subrev`, `v_mul`, `v_min`, `v_max`, `v_fma`, `v_fmac`, `v_fmamk`, `v_fmaak` ;
  `v_cvt_f32_i32`, `v_cvt_f32_u32`, `v_cvt_i32_f32`, `v_cvt_u32_f32` ; `v_add_nc_u32`, `v_sub_nc_u32`,
  `v_subrev_nc_u32`, `v_and_b32`, `v_or_b32`, `v_xor_b32`, `v_lshlrev_b32`, `v_lshrrev_b32`, `v_ashrrev_i32`,
  `v_mul_lo_u32` ; les comparaisons f32, i32 et u32 (`v_cmp_*`, `v_cmpx_*`, sauf `_class`) ; `v_interp_p1_f32`,
  `v_interp_p2_f32`, `v_interp_mov_f32`. Toute autre instruction (scalaire, mémoire, DPP, échantillonnage,
  exports, branches) garde le **chemin générique** (genre 0).
- **Exécution** (`runFast`) : l'instruction est calculée pour les 32 voies d'un coup (chaque source lue pour
  toutes les voies : une ligne de VGPR ou une seule valeur), et le résultat écrit dans les voies actives. Pour
  chaque voie, ce sont les opérations du chemin générique, dans le même ordre : modificateurs, dénormaux
  vidés en entrée et en sortie selon `FLOAT_MODE`, `omod` puis `clamp`. Pour `v_interp_*`, les différences
  de paramètres d'un triangle (P1 − P0, P2 − P0) sont calculées une fois par suite de voies du même triangle.
- Une table `fast` vide fait passer tout le programme par le chemin générique, comme jusqu'à la v0.15 : les
  tests et les mesures s'en servent comme point de comparaison.

### 14.2 Images identiques

- **Images** : les 9 dessins de débit (§12.7, §13.7, puis la texture à 5 niveaux de §15), sur des cibles de
  64 × 48 et 320 × 180, avec 1 et 4 threads : **36 dessins identiques au bit près** entre programmes
  pré-décodés et chemin générique, soit 9 828 864 pixels, toutes les cibles (`mrt0` à `mrt7`) et la profondeur
  comprises (`Rdna3dTest.PredecodedProgramsDrawTheImagesOfTheGenericPath`).
- **Programmes aléatoires** (`RdnaInterpreterTest.PredecodedRandomProgramsGiveTheResultsOfTheGenericPath`) :
  les programmes aléatoires de la v0.10 (3 familles) dans les 4 modes de dénormaux, en shaders de pixels
  (vagues de 32 et de 7 voies : EXEC partiel) et en shaders de calcul ; registres et masques identiques.
- **Interpolation aléatoire** (`PredecodedInterpolationGivesTheResultsOfTheGenericPath`) : `v_interp_p1` /
  `p2` / `mov` d'attributs et de canaux au hasard, arithmétique f32 avec `abs`, `neg`, `clamp`, `omod`,
  comparaisons, `v_cndmask`, `v_cmpx` (EXEC réduit puis rétabli avant les exports), K spéciaux de
  `v_fmamk` / `v_fmaak` (dénormal), accumulateur dénormal de `v_interp_p2`, paramètres de sommets dénormaux,
  zéros des deux signes, infinis et NaN, voies de 3 triangles en suites et en alternance, vagues de 32, 13 et
  1 voie, 4 modes de dénormaux.
- **Une exception, sans effet sur les images** : la charge utile d'un NaN. Quand une opération reçoit deux
  NaN, celui qu'elle rend dépend du code produit par le compilateur C++ (l'ordre des opérandes d'une
  opération commutative est son choix), dans le chemin générique comme dans le chemin rapide. Mesuré : le
  chemin générique seul rend `0xFFD7CC7A` en Release là où il rend `0x7FC31D70` en Debug. Le test compare donc
  les bits, sauf la charge utile des NaN ; le rendu convertit une couleur NaN et une profondeur NaN en 0.
- **Contre-épreuves** (défaut injecté dans le chemin rapide, tests relancés, défaut retiré) : **11 sur 11
  détectées** après renforcement des tests ; la première version des tests en manquait 3 (voies inactives
  écrites, K dénormal de `v_fmamk` vidé, accumulateur dénormal de `v_interp_p2` non vidé), d'où l'EXEC réduit puis
  rétabli, les K et les accumulateurs dénormaux ajoutés. Défauts : `ngt` faux sur NaN, K de `v_fmamk` vidé de
  ses dénormaux, paramètres du premier triangle pour toute la vague, `omod` ignoré, dénormaux du résultat
  gardés, voies inactives écrites, masque de comparaison sans EXEC, modificateurs de `v_cndmask` ignorés,
  registres de la vague précédente non remis à zéro, décalage arithmétique rendu logique, accumulateur
  dénormal de `v_interp_p2` non vidé.

### 14.3 Gain mesuré

Test `Rdna3dTest.ReferenceThroughput` (`PS5V_SHADER_BENCH=1`, Release, machine de mesure à 4 threads
matériels, partagée) : les 9 dessins de la scène de §13.7 (le dernier, texture à 5 niveaux, ajouté en v0.16),
chacun avec les programmes pré-décodés puis avec leur table vidée (chemin générique, comme en v0.15), dans
le même binaire ; meilleur temps sur 3 passes, en ms par dessin. Les deux colonnes ont les quads (§15).

64 × 48 :

| Dessin | Triangles | Pixels ombrés | Générique, 1 thread | Pré-décodé, 1 thread | Gain | Générique, 4 threads | Pré-décodé, 4 threads | Gain |
|---|--:|--:|--:|--:|--:|--:|--:|--:|
| couleur, profondeur | 1 458 | 4 443 | 2,16 | 1,55 | ×1,39 | 2,19 | 1,51 | ×1,45 |
| couleur sans profondeur | 1 458 | 8 292 | 2,65 | 2,02 | ×1,31 | 2,71 | 2,03 | ×1,33 |
| texture × couleur, profondeur | 1 458 | 4 443 | 2,80 | 1,96 | ×1,43 | 2,78 | 1,95 | ×1,43 |
| transparents (mélange) | 200 | 4 109 | 0,82 | 0,69 | ×1,19 | 0,83 | 0,69 | ×1,20 |
| cubes, faces arrière éliminées | 720 | 6 722 | 1,62 | 1,23 | ×1,32 | 1,61 | 1,23 | ×1,31 |
| G-buffer (3 cibles, `mrtz`) | 1 458 | 8 292 | 4,31 | 2,99 | ×1,44 | 4,33 | 2,97 | ×1,46 |
| 8 cibles | 1 458 | 4 443 | 2,77 | 2,10 | ×1,32 | 2,85 | 2,06 | ×1,38 |
| 2 textures échantillonnées | 1 458 | 4 443 | 3,16 | 2,26 | ×1,40 | 3,02 | 2,31 | ×1,31 |
| texture à 5 niveaux, LOD implicite | 1 458 | 4 443 | 2,94 | 2,04 | ×1,44 | 2,91 | 2,02 | ×1,44 |

1280 × 720 :

| Dessin | Triangles | Pixels ombrés | Générique, 1 thread | Pré-décodé, 1 thread | Gain | Générique, 4 threads | Pré-décodé, 4 threads | Gain |
|---|--:|--:|--:|--:|--:|--:|--:|--:|
| couleur, profondeur | 1 458 | 1 338 085 | 159 | 130 | ×1,23 | 46 | 39 | ×1,18 |
| couleur sans profondeur | 1 458 | 2 482 506 | 256 | 204 | ×1,25 | 69 | 57 | ×1,20 |
| texture × couleur, profondeur | 1 458 | 1 338 085 | 268 | 169 | ×1,59 | 70 | 47 | ×1,49 |
| transparents (mélange) | 200 | 1 228 727 | 128 | 102 | ×1,25 | 35 | 29 | ×1,20 |
| cubes, faces arrière éliminées | 720 | 2 018 977 | 224 | 176 | ×1,28 | 63 | 52 | ×1,23 |
| G-buffer (3 cibles, `mrtz`) | 1 458 | 2 482 508 | 547 | 317 | ×1,72 | 146 | 88 | ×1,66 |
| 8 cibles | 1 458 | 1 338 085 | 312 | 248 | ×1,26 | 84 | 70 | ×1,20 |
| 2 textures échantillonnées | 1 458 | 1 338 085 | 374 | 265 | ×1,41 | 96 | 70 | ×1,37 |
| texture à 5 niveaux, LOD implicite | 1 458 | 1 338 085 | 273 | 215 | ×1,27 | 75 | 58 | ×1,29 |

Gain : **×1,19 à ×1,44** sur un thread en 64 × 48, **×1,23 à ×1,72** en 1280 × 720 (×1,20 à ×1,46 et ×1,18 à
×1,66 sur 4 threads). Il est le plus grand sur les shaders les plus longs (G-buffer, texture) : seule
l'exécution des shaders est accélérée ; rastérisation, profondeur et écriture des pixels ne changent pas
(§14.4).

### 14.4 Profil

callgrind (valgrind 3.22, Release avec informations de débogage), **un dessin** couleur-profondeur 1280 × 720
sur un thread (scène de §13.7 : 1 338 085 pixels ombrés, 45 283 vagues, 93 107 voies auxiliaires),
instructions exécutées par `SoftwareGpu::drawRdnaPipeline` et ce qu'elle appelle (collecte basculée sur ce seul
symbole) :

| Partie | Chemin générique | Pré-décodé |
|---|--:|--:|
| vagues de pixels (`runRdnaPixelWave` : interprète) | 1 496 M (61 %) | 854 M (47 %), **−43 %** |
| reste : sommets, découpage, rastérisation par quads, poids, profondeur, regroupement en vagues, écriture | 969 M (39 %) | 959 M (53 %) |
| total | 2 466 M | 1 813 M, **−26 %** |

En v0.14, 71 % des instructions du test de débit entier étaient dans l'interprétation des shaders de pixels ;
sur ce dessin au shader court (interpolation de la couleur et export), c'est 61 % par le chemin générique et
47 % une fois pré-décodé. Le reste du dessin, surtout la **rastérisation par pixel** (poids barycentriques en
double, correction de perspective, profondeur, fragments), pèse désormais plus que l'interprète : c'est le
prochain à réduire (feuille de route, 0.17 ; fait, §16.3).

## 15. Quads 2 × 2, dérivées et mipmaps (v0.16)

Les vagues de pixels de la référence sont formées de **quads 2 × 2**, avec des **voies auxiliaires** ; le
niveau de détail d'`image_sample` est calculé sur chaque quad ; les textures ont jusqu'à 16 **niveaux** et
`image_sample_b` ajoute un biais. Comme aux §11 à §13, ce sont des **conventions du projet**, comparées à
Vulkan sur **llvmpipe** ; rien n'est vérifié sur un GPU RDNA 2 ni sur une PS5. Shaders ajoutés, écrits pour le
projet et compilés par LLVM : `gfx_ps_mip` (coordonnées interpolées, `image_sample`) et `gfx_ps_mip_bias`
(même chose avec `image_sample_b`, biais dans la constante 4).

### 15.1 Quads et voies auxiliaires (`SoftwareGpu::drawRdnaPipeline`)

1. **Rastérisation par quads** (`rasterizeQuads`) : quads alignés (x et y pairs), en lignes de quads ; les
   fonctions d'arête des 4 centres sont avancées d'un quad à l'autre par pas entiers (int64), qui donnent
   exactement les entiers de l'évaluation directe ; mêmes pixels couverts et mêmes poids que la rastérisation
   par pixel (testé) ; les autres pixels du quad reçoivent leurs fonctions d'arête au centre, **extrapolées**
   (poids négatifs), et la même correction de perspective. Le masque de couverture est calculé d'abord : un
   quad sans pixel couvert est sauté ; les poids d'un quad ne sont calculés qu'après le test de profondeur
   précoce de ses 4 pixels, s'il en reste un vivant.
2. Un pixel est **vivant** s'il est couvert, dans la cible et la tuile, et passe le test de profondeur précoce.
   Un quad sans pixel vivant n'est pas lancé ; les autres pixels d'un quad lancé sont des **voies
   auxiliaires** (`SoftwareGpu::rdnaHelperLanes()`).
3. Une vague de pixels prend des quads entiers : `max(4, voies & ~3)` voies (32 par défaut), les voies 4q à
   4q + 3 étant le quad q (haut-gauche, haut-droit, bas-gauche, bas-droit). Les tuiles ont un côté pair
   (`setRdnaTileSize` arrondit) : un quad n'est jamais coupé entre deux tuiles. La règle de regroupement de la
   v0.15 (§13.1) s'applique aux pixels vivants : si l'un d'eux revient, la vague en attente est exécutée
   d'abord.
4. **EXEC initial = les voies vivantes** ; les voies auxiliaires ne s'exécutent qu'après `s_wqm_b32`
   (mode quad entier : chaque groupe de 4 voies devient actif s'il a une voie active), que LLVM place au
   début des shaders du projet qui échantillonnent. Leurs exports sont **ignorés** : elles n'écrivent ni
   couleur ni profondeur. Les images des shaders sans échantillonnage ne changent donc pas (tous les tests
   d'images antérieurs passent sans modification).
5. Coût mesuré (§15.7) : en 64 × 48, avec des petits triangles, 30 à 47 % des voies lancées sont
   auxiliaires et les dessins prennent ×1,14 à ×1,41 du temps d'avant les quads ; en 1280 × 720, 2,6 à 6,5 %
   de voies auxiliaires, et ×0,83 à ×1,04 du temps (les pas entiers compensent leur coût).

### 15.2 Textures à plusieurs niveaux (convention du projet)

- **Mot de texture** des paquets `DRAW_RDNA*` : bit 13 = filtrage linéaire entre niveaux (sinon le niveau le
  plus proche), bits 17..14 = niveaux − 1 (1 à 16) ; bits 31..18 non nuls : refus (gpu-commands.md).
- **Chaîne empilée dans une surface** : le niveau l (`max(1, L >> l) × max(1, H >> l)` texels, L × H = niveau
  0) est rangé à x = 0, y = somme des hauteurs des niveaux précédents ; la surface a la largeur du niveau 0 et
  exactement la hauteur de la chaîne. La hauteur du niveau 0 se déduit de celle de la surface et du nombre de
  niveaux (elle est unique : la hauteur de la chaîne croît avec elle). Exemple : 32 × 24 à 6 niveaux = surface
  de 32 × 47 (24 + 12 + 6 + 3 + 1 + 1).
- **Refus** au dessin : aucune hauteur du niveau 0 ne remplit exactement la surface ; plus de niveaux que
  ⌊log2(max(L, H))⌋ + 1 (la limite de Vulkan).
- **Descripteurs** (§13.2) : `s[8k+1]`, `s[8k+2]` = taille du niveau 0, `s[8k+3]` = nombre de niveaux ;
  `s[8k+7]` = bit 0 filtrage linéaire entre niveaux, bits 4..1 = LOD maximal de l'échantillonneur (son dernier
  niveau).

### 15.3 Niveau de détail et filtrage entre niveaux (définition du projet)

1. **λ d'un quad**, à partir des adresses (s, t) de ses voies haut-gauche (HG), haut-droite (HD) et bas-gauche
   (BG), actives ou non, en double : `dsdx = (s_HD − s_HG)·L`, `dtdx = (t_HD − t_HG)·H`, `dsdy = (s_BG − s_HG)·L`,
   `dtdy = (t_BG − t_HG)·H` (L × H : niveau 0), puis `λ = ½·log2(max(dsdx² + dtdx², dsdy² + dtdy²))`. Les
   4 voies du quad ont le même λ (dérivées grossières : la voie bas-droite ne sert pas).
2. `image_sample` : λ ; `image_sample_b` : λ + biais, le biais étant sa première adresse, par voie, borné à
   [−16, 16] (`maxSamplerLodBias` de llvmpipe) ; `image_sample_l` : λ = sa troisième adresse ;
   `image_sample_lz` : 0.
3. λ NaN → 0 ; `d = clamp(λ, 0, q)`, q = dernier niveau.
4. **Niveau le plus proche** : niveau 0 si `d ≤ 0,5`, sinon `⌈d + 0,5⌉ − 1` (formule de la spécification
   Vulkan : aux seuils exacts k + 0,5, le niveau le plus fin).
5. **Linéaire entre niveaux** : `h = ⌊d⌋`, `b = min(h + 1, q)`, `δ = d − ⌊d⌋` arrondi en float ;
   `(1 − δ)·T_h + δ·T_b` en float, les deux produits puis la somme, sans multiplication-addition fusionnée ;
   δ = 0 : le niveau h seul.
6. Chaque niveau est échantillonné comme au §13.3 (au plus proche ou bilinéaire, adressage) avec sa propre
   taille. Le même filtre sert à l'agrandissement et à la réduction (`magFilter = minFilter`).

### 15.4 Traduction Vulkan

- `VkSampler` : `mipmapMode` linéaire ou au plus proche (bit 13), `minLod = 0`, `maxLod = niveaux − 1`,
  `mipLodBias = 0`.
- Une `VkImage` à `niveaux` niveaux par (surface, nombre de niveaux), créée au premier usage, **recopiée**
  depuis les niveaux empilés à chaque dessin qui l'échantillonne (`vkCmdCopyImage`, un niveau par région) ;
  détruite avec sa surface.
- `image_sample` → `OpImageSampleImplicitLod` (Vulkan calcule le LOD sur ses propres quads, invocations
  auxiliaires comprises) ; `image_sample_b` → `ImplicitLod` avec l'opérande `Bias` ; `image_sample_l` →
  `ExplicitLod` (`Lod`) ; `image_sample_lz` → `ExplicitLod` 0.

### 15.5 Écart avec llvmpipe (mesuré)

Tests `RdnaMipVulkanTest.LevelOfDetailGapIsMeasured` et `X86MipmapsTest.VulkanLevelsOfDetailAreMeasured` :
mêmes dessins par la référence et par Vulkan sur llvmpipe (LLVM 20.1.2, 256 bits).

| Mesure | Résultat |
|---|---|
| Niveau le plus proche, λ de −0,5 à 6,5 par pas de 1/64, en x puis en y (texture 64 × 64 à 7 niveaux, une couleur par niveau, 898 dessins) | même niveau partout sauf **1 120 pixels sur 2 758 656**, tous à un seuil exact k + 0,5 |
| Biais d'`image_sample_b` à λ = 0, de −0,5 à 6,5 par 1/64 | même niveau sauf aux seuils exacts : 9 216 pixels sur 1 379 328 (3 dessins entiers) |
| Seuils exacts du programme `mipmaps` (λ = 0, biais 0,5, 1,5, 2,5, 3,5) | llvmpipe prend le niveau le plus fin à 0,5 et 2,5, comme la référence, et le plus grossier à 1,5 et 3,5 (tous les pixels). Avec la ligne précédente (fin à 0,5, 2,5, 4,5, grossier à 1,5, 3,5, 5,5), c'est compatible avec un arrondi de d au pair le plus proche : **hypothèse**, non vérifiée dans le code de llvmpipe |
| Position entre niveaux (linéaire entre niveaux, une couleur par niveau, λ de 0 à 6) | écart de λ moyen **0,0304**, au plus **0,0471** (3 072 pixels sur 1 182 720 identiques) : llvmpipe semble approcher `log2` (hypothèse), la référence le calcule en double |
| Biais en perspective (0,75, 1,3, 2,25 × 2 échelles), niveau le plus proche | 709 pixels sur 17 976 d'un autre niveau, tous à 0,0412 au plus d'un seuil (λ de la référence) |
| Couleurs, `gfx_ps_sample` (6 λ × 8 états, texture de bruit) | au plus **11** (67 132 pixels différents sur 147 456) |
| Couleurs, `gfx_ps_mip` en perspective (3 échelles × 8 états) | au plus **12** ; au plus 1 dans les états au niveau le plus proche |
| Couleurs, `gfx_ps_mip_bias` (biais de −2 à 40, 2 états) | au plus 10 en linéaire entre niveaux ; 228 au plus sur quelques pixels au niveau le plus proche (niveau différent près d'un seuil) |
| LOD donné (`image_sample_l` de −1 à 9, `image_sample_lz`) | au plus **1** (780 pixels sur 18 432) : les filtres seuls |
| Programme `mipmaps` en mode `compare` (dessins de 3 072 pixels) | `image_sample_l` / `_lz` : 0 ; LOD implicite en perspective : 8 912 pixels, au plus 11 ; carré au niveau le plus proche : 6 061 pixels, au plus 171 ; carré linéaire entre niveaux : 26 561, au plus 202 ; `image_sample_b` : 6 183, au plus 233 ; carré aux seuils : 13 248 (les 4 dessins à 1,5 et 3,5 entiers, 960 pixels à ±1 à 0,5) |

Les grands écarts (171 à 233) viennent du niveau choisi près des seuils et de la répétition miroir sur les
plus petits niveaux (2 × 1, 1 × 1 texels), où le miroir de llvmpipe diffère sur les bords exacts des texels
(§13.5). Rien de cela n'est une mesure du matériel : llvmpipe n'est pas un GPU RDNA 2.

### 15.6 Validation

| Vérification | Résultat |
|---|---|
| Quads contre la rastérisation par pixel : 3 000 triangles aléatoires (un sur 7 très mince), boîtes et tuiles variées | mêmes pixels couverts et mêmes fonctions d'arête ; 139 654 quads, 476 422 pixels couverts, 82 194 voies auxiliaires (14,7 %) |
| Voies auxiliaires : EXEC initial = voies vivantes, actives après `s_wqm_b32`, exports ignorés | testé ; 30 triangles en perspective : 13 554 fragments, 1 590 voies auxiliaires, 483 vagues ; images de tous les tests antérieurs inchangées |
| Chaîne de niveaux : hauteur de la chaîne, niveau 0 déduit de la surface, position des niveaux, nombre maximal | toutes les hauteurs de 1 à 299 × 1 à 16 niveaux retrouvées |
| Référence contre un modèle C++ indépendant (`RdnaMipTest`) : niveau le plus proche ou linéaire entre niveaux, filtres, adressages, agrandi, anisotrope, au-delà du dernier niveau, chaîne de 3 niveaux, coordonnées NaN | **72 images identiques** au bit près |
| Seuils du niveau le plus proche, sans modèle : biais de −1 à 9 dont 0,5, 1,5, 2,5, 5,5 exacts | niveau attendu partout (le plus fin aux seuils) |
| Paquets : mot de texture | niveaux et filtrage entre niveaux portés par les bits 17..13 ; 3 refus avec leur message (chaîne qui ne remplit pas la surface, trop de niveaux, bits 31..18) |
| Programme x86-64 **`mipmaps`** : 2 textures de 6 et 5 niveaux, carré à 4 λ × 8 états, triangles en perspective (LOD implicite, biais, LOD donné), carré aux seuils exacts, 3 refus | sortie **identique** au calcul indépendant de `scripts/x86-test-outputs.py mipmaps`, en interprétation et en recompilation dynamique, statique et PIE |
| Chemin pré-décodé | §14.2 : 36 dessins identiques au bit près, dont la texture à 5 niveaux |
| Décodage | `image_sample_b` ajouté à la liste du sous-ensemble (4 997 instructions) ; **25 shaders** (702 instructions) identiques à `llvm-objdump` ; `spirv-val` valide `gfx_ps_mip` et `gfx_ps_mip_bias` |
| **Contre-épreuves** (défaut injecté, tests relancés, défaut retiré) | C++ : **9 sur 9 détectées** — dérivée en y prise sur la voie bas-droite (5 tests en échec), hauteur de texture = largeur (2), niveau ⌊d + 0,5⌋ (1, puis 3 avec le programme `mipmaps` renforcé), poids entre niveaux inversés (5), biais ignoré (3), voies auxiliaires actives dès le début (1), chaîne incomplète acceptée (2), `maxLod` 0 dans Vulkan (1), pas d'arête faux dans un coin du quad (7) ; Python : **5 sur 5** — dérivée en y prise sur la voie haut-droite, niveau ⌊d + 0,5⌋, poids inversés, biais ignoré, voies auxiliaires non extrapolées |

Erreurs trouvées pendant la mise au point : la contre-épreuve Python ⌊d + 0,5⌋ n'était vue par aucune ligne
du programme `mipmaps` (aucun de ses dessins ne tombait exactement sur un seuil), d'où le carré aux seuils
exacts (λ = 0 exactement, biais 0,5 à 3,5) ; les tests de décodage et de `spirv-val` n'avaient pas reçu les deux
nouveaux shaders ; la première version des quads coûtait 15 % d'instructions de plus sur un dessin 1280 × 720
(12 fonctions d'arête évaluées par quad, poids calculés pour les quads sans pixel vivant), d'où les pas
entiers et le calcul différé des poids (§15.7) ; un `resize` des exports à chaque vague coûtait plus que ce
qu'il remplaçait (314 M instructions de remise à zéro, vues par callgrind), d'où un tableau qui ne fait que
grandir ; le premier profil de §14.4 basculait la collecte de callgrind sur tout nom contenant
`drawRdnaPipeline`, et les fonctions internes de ce nom la coupaient : il a été refait sur le seul symbole.

### 15.7 Débit

Même mesure qu'au §14.3 (meilleur de 3 passes alternées), chemin pré-décodé, contre le binaire d'avant les quads
(commit `f0fe73a` : même pré-décodage, pixels pris un par un dans les vagues) ; temps en ms par dessin. La
texture à 5 niveaux n'existe pas avant les quads.

64 × 48 :

| Dessin | Fragments par vague, sans quads → avec | Voies auxiliaires | Sans quads, 1 thread | Avec quads, 1 thread | Avec / sans | Sans quads, 4 threads | Avec quads, 4 threads | Avec / sans | llvmpipe |
|---|--:|--:|--:|--:|--:|--:|--:|--:|--:|
| couleur, profondeur | 23,0 → 14,4 | 47,0 % | 1,31 | 1,55 | ×1,18 | 1,33 | 1,51 | ×1,14 | 1,98 |
| couleur sans profondeur | 24,0 → 15,7 | 43,6 % | 1,55 | 2,02 | ×1,30 | 1,59 | 2,03 | ×1,28 | 2,16 |
| texture × couleur, profondeur | 23,0 → 14,4 | 47,0 % | 1,48 | 1,96 | ×1,32 | 1,48 | 1,95 | ×1,32 | 2,73 |
| transparents (mélange) | 28,3 → 18,2 | 38,7 % | 0,51 | 0,69 | ×1,35 | 0,50 | 0,69 | ×1,38 | 0,67 |
| cubes, faces arrière éliminées | 31,3 → 22,0 | 29,6 % | 1,07 | 1,23 | ×1,15 | 1,08 | 1,23 | ×1,14 | 0,94 |
| G-buffer (3 cibles, `mrtz`) | 24,2 → 15,2 | 45,2 % | 2,12 | 2,99 | ×1,41 | 2,15 | 2,97 | ×1,38 | 2,84 |
| 8 cibles | 23,0 → 14,4 | 47,0 % | 1,70 | 2,10 | ×1,24 | 1,70 | 2,06 | ×1,21 | 2,71 |
| 2 textures échantillonnées | 23,0 → 14,4 | 47,0 % | 1,72 | 2,26 | ×1,31 | 1,76 | 2,31 | ×1,31 | 2,92 |
| texture à 5 niveaux, LOD implicite | — → 14,4 | 47,0 % | — | 2,04 | — | — | 2,02 | — | 2,41 |

1280 × 720 :

| Dessin | Fragments par vague, sans quads → avec | Voies auxiliaires | Sans quads, 1 thread | Avec quads, 1 thread | Avec / sans | Sans quads, 4 threads | Avec quads, 4 threads | Avec / sans | llvmpipe |
|---|--:|--:|--:|--:|--:|--:|--:|--:|--:|
| couleur, profondeur | 31,5 → 29,5 | 6,5 % | 143 | 130 | ×0,91 | 40 | 39 | ×0,98 | 12,7 |
| couleur sans profondeur | 31,6 → 29,9 | 5,5 % | 230 | 204 | ×0,89 | 63 | 57 | ×0,92 | 12,8 |
| texture × couleur, profondeur | 31,5 → 29,5 | 6,5 % | 174 | 169 | ×0,97 | 48 | 47 | ×0,98 | 23,7 |
| transparents (mélange) | 31,7 → 30,3 | 4,5 % | 115 | 102 | ×0,89 | 34 | 29 | ×0,86 | 8,5 |
| cubes, faces arrière éliminées | 31,9 → 31,1 | 2,6 % | 212 | 176 | ×0,83 | 58 | 52 | ×0,89 | 14,7 |
| G-buffer (3 cibles, `mrtz`) | 31,6 → 29,8 | 5,9 % | 332 | 317 | ×0,95 | 91 | 88 | ×0,96 | 28,7 |
| 8 cibles | 31,5 → 29,5 | 6,5 % | 255 | 248 | ×0,97 | 68 | 70 | ×1,04 | 33,0 |
| 2 textures échantillonnées | 31,5 → 29,5 | 6,5 % | 265 | 265 | ×1,00 | 70 | 70 | ×1,01 | 17,8 |
| texture à 5 niveaux, LOD implicite | — → 29,5 | 6,5 % | — | 215 | — | — | 58 | — | 15,2 |

- En 64 × 48, les triangles couvrent peu de pixels : 30 à 47 % des voies lancées sont auxiliaires, il reste 14
  à 22 fragments vivants par vague au lieu de 23 à 31, et les dessins prennent **×1,14 à ×1,41** du temps d'avant.
- En 1280 × 720, 2,6 à 6,5 % de voies auxiliaires ; la rastérisation par pas entiers compense leur coût :
  **×0,83 à ×1,04** du temps d'avant. callgrind, dessin « couleur sans profondeur » 1280 × 720 sur un thread
  (même méthode qu'au §14.4) : 2 862 M instructions avant les quads, 3 282 M avec la première version des
  quads (+15 %), 2 811 M après les pas entiers, le calcul différé des poids et les exports gardés (−2 % sur
  avant) ; 78 520 vagues avant, 82 984 après, fragments identiques (2 482 506).
- llvmpipe reste **2,0 à 4,5 fois** plus rapide que la référence sur 4 threads en 1280 × 720 ; en 64 × 48, la
  référence sur 4 threads prend de 0,71 à 1,31 fois son temps.

### 15.8 Limites

- `DPP quad_perm` (et les autres échanges entre voies d'un quad) dans un shader de pixels : **reporté** ; les
  dérivées ne servent qu'au niveau de détail d'`image_sample` / `_b`. Pas de dérivées explicites
  (`image_sample_d` refusé), ni de `v_interp` sur les voies auxiliaires hors `s_wqm_b32`. **v0.17** : échanges
  dans les quads et `image_sample_d` faits (§16).
- Dérivées grossières (une par quad, sans la voie bas-droite) ; λ en double avec un vrai `log2`, alors que
  llvmpipe semble l'approcher (§15.5) : le niveau choisi diffère près des seuils.
- Pas de filtrage anisotrope, ni de `minLod` / `maxLod` / biais propres à l'échantillonneur : le biais vient
  seulement d'`image_sample_b`.
- Niveaux empilés dans une surface RGBA8 : le programme invité les calcule lui-même (pas de génération de
  mipmaps) ; Vulkan les recopie à chaque dessin.
- Voies auxiliaires : 30 à 47 % des voies lancées sur les petits triangles en 64 × 48, qui prennent ×1,14 à
  ×1,41 du temps d'avant les quads (§15.7). **v0.17** : plus de voies auxiliaires pour les shaders qui ne voient
  pas leurs quads (§16.1).
- Aux seuils exacts k + 0,5, la référence suit la règle de la spécification Vulkan (le niveau le plus fin) ;
  llvmpipe prend le niveau le plus grossier à 1,5, 3,5 et 5,5 (§15.5).

## 16. Rastérisation plus rapide, échanges dans les quads et dérivées données (v0.17)

Deux parties : le rendu de référence dessine les **mêmes images au bit près** plus vite (§16.1 à §16.3) ; les
shaders de pixels peuvent **échanger des valeurs entre les voies d'un quad** (`DPP quad_perm`, `ds_swizzle_b32`
en mode quad), ce qui donne les dérivées fines et grossières écrites par LLVM, et `image_sample_d` échantillonne
avec des dérivées données (§16.4 à §16.9). Comme aux §11 à §15, ce sont des **conventions du projet**, comparées à
Vulkan sur **llvmpipe** ; rien n'est vérifié sur un GPU RDNA 2 ni sur une PS5. Shaders ajoutés, écrits pour le
projet et compilés par LLVM : `gfx_ps_deriv`, `gfx_ps_swizzle` et `gfx_ps_grad` (28 shaders en tout).

### 16.1 Rastérisation plus rapide (`SoftwareGpu::drawRdnaPipeline`)

1. **Rangées de quads bornées** : une fonction d'arête est affine ; sur le quad j d'une rangée, sa plus grande
   valeur parmi les 4 centres est `rangée + 2·j·dx + max(0, dx) + max(0, dy)`. Un quad dont cette valeur est sous
   le biais d'une arête n'a aucun pixel couvert. Les bornes de j se calculent en entiers (planchers et plafonds
   de quotients int64), avant de parcourir la rangée : les mêmes quads sont dessinés, les autres ne sont plus
   visités.
2. **Vagues compactes** : un shader de pixels qui ne peut pas voir les autres voies de ses quads — ni
   `s_wqm_b32`, ni `image_sample` / `_b` (niveau de détail implicite), ni échange entre voies
   (`RdnaProgram::quadLanes` faux) — reçoit les **seuls pixels ombrés**, 32 par vague, **sans voies
   auxiliaires**. Sa sortie ne dépend pas de la composition des vagues (sauf `v_readfirstlane_b32`, déjà non
   fixée au §13.1). `setRdnaCompactWaves(false)` rétablit les quads entiers de la v0.16, pour les tests. Les
   shaders qui voient leurs quads gardent les quads entiers et leurs voies auxiliaires.
3. **Poids et perspective : pas de calcul de proche en proche.** Chaque poids est un quotient arrondi
   correctement (`double(w_k) / double(aire)`), puis divisé par le w du sommet. Avancer d'un pixel en ajoutant un
   pas ferait un arrondi de plus à chaque pas et donnerait d'autres bits, alors que le critère est l'identité au
   bit près. Les poids sont donc toujours calculés pixel par pixel, mais les 4 voies d'un quad sont rangées en
   colonnes : le compilateur prend deux voies par instruction, chacune par les mêmes opérations, dans le même
   ordre.
4. **Écriture** : seules les cibles liées sont parcourues ; la conversion OUTF (§12) se fait sans branchement
   (`packUnorm8`) ; l'arrondi au pair le plus proche n'appelle plus la bibliothèque C (`x + 2²³` en float,
   `nearestEven`), ce qui a été comparé à `std::nearbyint` sur tout l'intervalle converti ; la comparaison de
   profondeur est en ligne ; une couleur exportée est remise à zéro à son premier export, au lieu de toute la
   structure des exports à chaque voie.
5. **Première passe sur plusieurs threads** quand le dessin est assez long pour payer le démarrage des threads :
   - les vagues de sommets (dès 2 048 sommets), chacune écrivant ses propres sommets ;
   - le découpage, l'élimination des faces et le 1/256 de pixel, par séries de triangles consécutifs (dès
     1 024 triangles, séries d'au moins 256), chacune avec ses sous-triangles et ses compteurs, remis dans
     l'ordre du dessin ;
   - la répartition en tuiles par bandes de rangées de tuiles (dès 2 048 sous-triangles).

   On obtient les mêmes listes, les mêmes compteurs et la même première erreur qu'avec un seul thread.
6. `-ffp-contract=off` sur `ps5v_gpu` : le compilateur ne fusionne jamais une multiplication et une addition,
   même pour un CPU qui a FMA. Les flottants restent calculés dans l'ordre écrit, un arrondi par opération.

### 16.2 Images identiques

| Vérification | Résultat |
|---|---|
| Hachage des images du banc (9 dessins de §15.7 × 64 × 48, 160 × 120 avec des tuiles de 64 et de 16, 1280 × 720 × 2 scènes × 1 et 4 threads) : toutes les cibles et la profondeur, avec les fragments et les compteurs de découpage | **144 images identiques** à celles du binaire de la v0.16 (code final de la v0.17) ; seuls les nombres de voies auxiliaires et de vagues changent |
| Rendu par tuiles (`TiledRenderingIsIdenticalForEveryThreadCountAndTileSize`), étendu à une scène de 13 200 triangles opaques et 1 500 transparents, surtout plus petits qu'un pixel, pour que la première passe passe sur les threads ; vagues compactes ou quads entiers | **168 images identiques** à la référence d'un thread (12 cas × 14 réglages : 1 à 8 threads, tuiles de 8 à 1024, vagues de 1, 7, 13 ou 32 voies, vagues par sous-triangle, quads entiers) : cibles, profondeur, compteurs de découpage, fragments |
| Arrondi sans bibliothèque C contre `std::nearbyint` : tous les floats de [0,25 ; 256), un sur 4 099 en dessous, un sur 65 537 de 256 à 2²³, les égalités k + 0,5 | identique |
| Conversion des couleurs sans branchement : NaN (des deux sortes et des deux signes), négatifs, −0, dénormaux, 1 et au-delà, +∞, un float sur 61 de [0, 1] | identique à la définition (§12) |
| Tous les tests d'images antérieurs (rendu de référence contre les modèles, Vulkan, programmes x86-64 et leurs calculs Python) | passent sans modification |

### 16.3 Gain mesuré

Même mesure qu'au §15.7 (meilleur de 3 passes alternées, binaire Release, 4 threads matériels), contre le binaire
de la v0.16 (`bb9d2f6`), sur le code final de la v0.17 ; temps en ms par dessin. Scène 1 = scène de §13.7 (1 458
triangles) ; scène 2 = 12 962 triangles, surtout plus petits qu'un pixel en 64 × 48.

64 × 48, scène 1 :

| Dessin | Voies auxiliaires (v0.16 → v0.17) | Fragments par vague | v0.16, 1 thread | v0.17, 1 thread | Gain | v0.16, 4 threads | v0.17, 4 threads | Gain |
|---|--:|--:|--:|--:|--:|--:|--:|--:|
| couleur, profondeur | 47,0 % → 0,0 % | 14,4 → 22,8 | 1,590 | 1,121 | ×1,42 | 1,550 | 0,957 | ×1,62 |
| couleur sans profondeur | 43,6 % → 0,0 % | 15,7 → 23,9 | 1,968 | 1,261 | ×1,56 | 2,006 | 1,124 | ×1,78 |
| texture × couleur, profondeur | 47,0 % → 0,0 % | 14,4 → 22,8 | 1,974 | 1,279 | ×1,54 | 1,927 | 1,173 | ×1,64 |
| transparents (mélange) | 38,7 % → 0,0 % | 18,2 → 28,3 | 0,681 | 0,352 | ×1,93 | 0,667 | 0,346 | ×1,93 |
| cubes, faces arrière éliminées | 29,6 % → 0,0 % | 22,0 → 31,0 | 1,213 | 0,693 | ×1,75 | 1,216 | 0,742 | ×1,64 |
| G-buffer (3 cibles, `mrtz`) | 45,2 % → 0,0 % | 15,2 → 24,0 | 2,965 | 1,667 | ×1,78 | 2,997 | 1,699 | ×1,76 |
| 8 cibles | 47,0 % → 0,0 % | 14,4 → 22,8 | 2,011 | 1,323 | ×1,52 | 1,976 | 1,294 | ×1,53 |
| 2 textures échantillonnées | 47,0 % → 0,0 % | 14,4 → 22,8 | 2,223 | 1,544 | ×1,44 | 2,308 | 1,508 | ×1,53 |
| texture à 5 niveaux, LOD implicite | 47,0 % → 47,0 % | 14,4 → 14,4 | 1,964 | 1,743 | ×1,13 | 2,058 | 1,751 | ×1,18 |

64 × 48, scène 2 :

| Dessin | Voies auxiliaires (v0.16 → v0.17) | Fragments par vague | v0.16, 1 thread | v0.17, 1 thread | Gain | v0.16, 4 threads | v0.17, 4 threads | Gain |
|---|--:|--:|--:|--:|--:|--:|--:|--:|
| couleur, profondeur | 48,2 % → 0,0 % | 13,9 → 21,7 | 11,6 | 8,841 | ×1,31 | 11,8 | 5,801 | ×2,03 |
| couleur sans profondeur | 39,5 % → 0,0 % | 17,6 → 26,4 | 23,2 | 13,3 | ×1,75 | 22,9 | 10,4 | ×2,20 |
| texture × couleur, profondeur | 48,2 % → 0,0 % | 13,9 → 21,7 | 13,1 | 9,448 | ×1,39 | 12,9 | 6,560 | ×1,96 |
| transparents (mélange) | 40,4 % → 0,0 % | 17,8 → 28,5 | 5,209 | 2,954 | ×1,76 | 5,352 | 2,731 | ×1,96 |
| cubes, faces arrière éliminées | 37,3 % → 0,0 % | 19,2 → 29,5 | 6,190 | 4,871 | ×1,27 | 6,353 | 3,408 | ×1,86 |
| G-buffer (3 cibles, `mrtz`) | 41,1 % → 0,0 % | 17,1 → 26,4 | 33,0 | 18,6 | ×1,77 | 33,2 | 15,1 | ×2,20 |
| 8 cibles | 48,2 % → 0,0 % | 13,9 → 21,7 | 12,6 | 10,2 | ×1,23 | 13,5 | 7,195 | ×1,88 |
| 2 textures échantillonnées | 48,2 % → 0,0 % | 13,9 → 21,7 | 13,6 | 10,3 | ×1,32 | 14,2 | 7,549 | ×1,88 |
| texture à 5 niveaux, LOD implicite | 48,2 % → 48,2 % | 13,9 → 13,9 | 12,7 | 10,9 | ×1,17 | 13,2 | 8,162 | ×1,61 |

1280 × 720, scène 1 :

| Dessin | Voies auxiliaires (v0.16 → v0.17) | Fragments par vague | v0.16, 1 thread | v0.17, 1 thread | Gain | v0.16, 4 threads | v0.17, 4 threads | Gain |
|---|--:|--:|--:|--:|--:|--:|--:|--:|
| couleur, profondeur | 6,5 % → 0,0 % | 29,5 → 31,5 | 127 | 73,6 | ×1,72 | 34,5 | 24,8 | ×1,39 |
| couleur sans profondeur | 5,5 % → 0,0 % | 29,9 → 31,6 | 196 | 119 | ×1,66 | 52,3 | 38,5 | ×1,36 |
| texture × couleur, profondeur | 6,5 % → 0,0 % | 29,5 → 31,5 | 165 | 109 | ×1,52 | 43,3 | 31,8 | ×1,36 |
| transparents (mélange) | 4,5 % → 0,0 % | 30,3 → 31,7 | 96,2 | 66,1 | ×1,46 | 26,2 | 21,6 | ×1,21 |
| cubes, faces arrière éliminées | 2,6 % → 0,0 % | 31,1 → 31,9 | 171 | 108 | ×1,58 | 46,1 | 35,0 | ×1,32 |
| G-buffer (3 cibles, `mrtz`) | 5,9 % → 0,0 % | 29,8 → 31,6 | 315 | 219 | ×1,44 | 84,3 | 62,0 | ×1,36 |
| 8 cibles | 6,5 % → 0,0 % | 29,5 → 31,5 | 236 | 159 | ×1,49 | 64,2 | 45,6 | ×1,41 |
| 2 textures échantillonnées | 6,5 % → 0,0 % | 29,5 → 31,5 | 259 | 204 | ×1,27 | 69,2 | 54,2 | ×1,28 |
| texture à 5 niveaux, LOD implicite | 6,5 % → 6,5 % | 29,5 → 29,5 | 214 | 173 | ×1,23 | 57,3 | 47,2 | ×1,21 |

1280 × 720, scène 2 :

| Dessin | Voies auxiliaires (v0.16 → v0.17) | Fragments par vague | v0.16, 1 thread | v0.17, 1 thread | Gain | v0.16, 4 threads | v0.17, 4 threads | Gain |
|---|--:|--:|--:|--:|--:|--:|--:|--:|
| couleur, profondeur | 7,2 % → 0,0 % | 29,3 → 31,4 | 634 | 361 | ×1,76 | 183 | 113 | ×1,63 |
| couleur sans profondeur | 4,5 % → 0,0 % | 30,3 → 31,7 | 2 389 | 1 538 | ×1,55 | 664 | 479 | ×1,39 |
| texture × couleur, profondeur | 7,2 % → 0,0 % | 29,3 → 31,4 | 750 | 453 | ×1,66 | 209 | 130 | ×1,61 |
| transparents (mélange) | 4,5 % → 0,0 % | 30,3 → 31,7 | 717 | 488 | ×1,47 | 210 | 163 | ×1,29 |
| cubes, faces arrière éliminées | 4,2 % → 0,0 % | 30,4 → 31,7 | 521 | 304 | ×1,71 | 149 | 97,5 | ×1,53 |
| G-buffer (3 cibles, `mrtz`) | 4,9 % → 0,0 % | 30,2 → 31,7 | 3 372 | 2 420 | ×1,39 | 892 | 690 | ×1,29 |
| 8 cibles | 7,2 % → 0,0 % | 29,3 → 31,4 | 941 | 586 | ×1,61 | 264 | 164 | ×1,61 |
| 2 textures échantillonnées | 7,2 % → 0,0 % | 29,3 → 31,4 | 1 026 | 713 | ×1,44 | 272 | 195 | ×1,40 |
| texture à 5 niveaux, LOD implicite | 7,2 % → 7,2 % | 29,3 → 29,3 | 882 | 625 | ×1,41 | 237 | 176 | ×1,35 |

Total des 9 dessins :

| Configuration | v0.16 | v0.17 | Gain |
|---|--:|--:|--:|
| 64 × 48, scène 1, 1 thread | 16,59 ms | 10,98 ms | ×1,51 |
| 64 × 48, scène 1, 4 threads | 16,71 ms | 10,59 ms | ×1,58 |
| 64 × 48, scène 2, 1 thread | 131,17 ms | 89,35 ms | ×1,47 |
| 64 × 48, scène 2, 4 threads | 133,37 ms | 66,96 ms | ×1,99 |
| 1280 × 720, scène 1, 1 thread | 1 780 ms | 1 230 ms | ×1,45 |
| 1280 × 720, scène 1, 4 threads | 477 ms | 361 ms | ×1,32 |
| 1280 × 720, scène 2, 1 thread | 11 233 ms | 7 488 ms | ×1,50 |
| 1280 × 720, scène 2, 4 threads | 3 082 ms | 2 207 ms | ×1,40 |

callgrind (même méthode qu'au §14.4 : binaires Release, un thread, collecte sur `drawRdnaPipeline` seul), scène 1
en 1280 × 720 :

| Dessin | Instructions, v0.16 → v0.17 | Interprète | Reste du dessin | Vagues de pixels |
|---|--:|--:|--:|--:|
| couleur, profondeur | 1 813 M → 1 401 M (−23 %) | 854 M (47 %) → 782 M (56 %) | 959 M → 619 M (−35 %) | 45 283 → 42 434 |
| couleur sans profondeur | 2 812 M → 2 268 M (−19 %) | 1 577 M (56 %) → 1 450 M (64 %) | 1 234 M → 818 M (−34 %) | 82 984 → 78 508 |

- Les voies auxiliaires disparaissent des 8 dessins dont le shader ne voit pas ses quads. Les vagues de
  64 × 48 passent de 14–22 à 22–31 fragments vivants, et les petits triangles ne paient plus les ×1,14 à
  ×1,41 du §15.7. La texture à 5 niveaux (LOD implicite) garde ses quads entiers ; elle gagne quand même
  ×1,13 à ×1,61 par les autres changements.
- Sur 4 threads, en 64 × 48, la scène 2 (12 962 triangles) gagne le plus (×1,61 à ×2,20). La cible tient dans
  une seule tuile : en v0.16, tout le dessin restait sur un thread (couleur et profondeur : 11,6 ms sur 1 thread,
  11,8 ms sur 4). En v0.17, la première passe se répartit sur les threads : 8,84 ms sur 1 thread, 5,80 ms sur 4.
- Ce qui reste : l'interprète pèse maintenant **56 à 64 %** des instructions de ces dessins (47 à 56 % en
  v0.16). Il ne baisse que de 8 %, parce qu'il exécute moins de vagues. Les FMA des shaders passent par la
  bibliothèque C (`__fmaf_fma3` : 32,1 M et 59,6 M instructions) ; avec l'appel et son enveloppe, c'est
  environ 10 % d'un dessin dans un profil intermédiaire. C'est une piste pour la 0.18.

### 16.4 Échanges dans les quads (référence, définition du projet)

1. **Autorisés dans un shader de pixels** :
   - `DPP quad_perm` (contrôle 0x00 à 0xFF) sur toutes les rangées et tous les bancs (`row_mask` et `bank_mask` =
     0xF) ;
   - `ds_swizzle_b32` en mode quad (bit 15 du décalage : 4 sélecteurs de 2 bits).

   La place d'un quad dans sa vague n'est fixée ni par la référence ni par Vulkan. Les autres échanges traversent
   les quads et sont **refusés au chargement**, avec leur raison : DPP `row_*`, `row_mask` ou `bank_mask`
   partiel, `ds_swizzle` en masque de bits, `ds_bpermute`, `v_readlane`, `v_permlane*`, `v_mbcnt`.
   `v_readfirstlane_b32` reste permis (§12). Un shader de pixels qui échange **ne doit pas brancher**, sinon il
   est refusé : dans la traduction, les quatre voies d'un quad doivent passer par les mêmes instructions.
2. Les voies 4q à 4q + 3 d'une vague sont le quad q (haut-gauche, haut-droit, bas-gauche, bas-droit), comme au
   §15.1. Un tel shader garde ses quads entiers (`quadLanes`), avec ses voies auxiliaires.
3. **Mode exact** (sans `s_wqm_b32`) : les voies auxiliaires restent hors d'EXEC.
   - `ds_swizzle_b32` qui lit une voie inactive donne **0**.
   - DPP dont la voie lue est inactive : la voie qui lit **garde sa valeur** (elle n'est pas écrite) sans
     `bound_ctrl`, et reçoit **0** avec `bound_ctrl`.

   C'est la sémantique lue dans la documentation (§11), appliquée au quad.
4. **Mode quad entier** (`s_wqm_b32` en tête, ce que LLVM écrit pour `llvm.amdgcn.wqm` et pour les dérivées) :
   les voies auxiliaires calculent aussi, avec leurs coordonnées extrapolées (§15.1). Les dérivées fines sont
   alors `quad_perm [1,1,3,3] − [0,0,2,2]` en x et `[2,3,2,3] − [0,1,0,1]` en y ; les dérivées grossières sont
   `[1,1,1,1] − [0,0,0,0]` et `[2,2,2,2] − [0,0,0,0]`. Leurs exports restent ignorés.

### 16.5 Traduction SPIR-V et Vulkan

- Une invocation par voie, comme au §12.5. Un échange lit la valeur des 4 invocations du quad par
  `OpGroupNonUniformQuadBroadcast` (portée sous-groupe, k = 0 à 3), puis choisit celle de la permutation par
  `OpSelect`. Une diffusion dont l'indice dépend de la voie n'est pas permise en SPIR-V 1.3 ; quatre diffusions
  à indice constant en tiennent lieu.
- L'EXEC de chaque voie suit la référence : au départ, `!HelperInvocation`. La place dans le quad vient de
  `FragCoord` (`(x & 1) | (y & 1) << 1`). `s_wqm_b32` active le quad entier (bit 0 des 4 invocations).
  `ds_swizzle_b32` donne 0 quand la voie lue est hors d'EXEC ; le DPP suit `bound_ctrl`.
- Capacités `GroupNonUniform` et `GroupNonUniformQuad` ; module **SPIR-V 1.3** ; instance et périphérique
  **Vulkan 1.1** quand le chargeur l'offre (sinon 1.0 comme avant).
- Le moteur Vulkan vérifie `VkPhysicalDeviceSubgroupProperties` : étape fragment et opérations de quad. Sans
  elles, il refuse le dessin avec un message. `PS5V_GPU_NO_QUAD=1` simule leur absence pour le test.
- **Profondeur précoce** : dans la référence, un pixel du quad qui échoue au test de profondeur précoce devient
  une voie auxiliaire. Vulkan ne garantit pas ce comportement. Les tests n'échangent pas de valeurs avec un test
  de profondeur actif.

### 16.6 `image_sample_d` (dérivées données) ; `image_sample_c` non fait

- Adresses, dans l'ordre où LLVM les range : `ds/dx, dt/dx, ds/dy, dt/dy, s, t`.
- λ = `½·log2(max((ds/dx·L)² + (dt/dx·H)², (ds/dy·L)² + (dt/dy·H)²))`, en double, par voie (L × H : niveau 0).
  Ensuite, les mêmes règles qu'au §15.3 : NaN → 0, borné au dernier niveau, niveau le plus proche ou linéaire
  entre niveaux, filtres et adressages du §13.3.
- Traduction : `OpImageSampleExplicitLod` avec l'opérande `Grad` (dx = (ds/dx, dt/dx), dy = (ds/dy, dt/dy)).
- `image_sample_c` (comparaison de profondeur) **n'est pas fait** : il faut un format de texture de profondeur,
  un opérateur de comparaison dans l'échantillonneur et une définition de la comparaison filtrée. C'est reporté
  (feuille de route) ; l'instruction reste refusée au décodage.

### 16.7 Écart avec llvmpipe (mesuré)

Tests `RdnaDerivVulkanTest.*` et `X86DerivativesTest.VulkanQuadOperationsAreCompared` : mêmes dessins par la
référence et par Vulkan sur llvmpipe (LLVM 20.1.2, 256 bits, Vulkan 1.1 et opérations de quad en fragment).

| Mesure | Résultat |
|---|---|
| Dérivées fines de f = (x·x)·c0 + y·c1 (`gfx_ps_deriv`, mrt0 et mrt1), 3 scènes | **24 768 pixels identiques au bit près** |
| Échanges en mode exact (`gfx_ps_swizzle` : `ds_swizzle_b32` qui lit une voie inactive, DPP avec et sans `bound_ctrl`) | **9 368 pixels identiques au bit près** |
| Dérivées grossières de u interpolé (mrt2, mrt3), plein écran (w = 1) | 3 072 / 3 072 identiques au bit près |
| Idem, 40 grands triangles en perspective | 872 et 928 sur 2 049 identiques au bit près ; 2 041 et 2 047 à 4 × 2⁻²⁴ près ; au plus 34 et 39 × 2⁻²⁴ |
| Idem, 300 petits triangles en perspective | 206 et 272 sur 1 071 identiques au bit près ; 817 et 885 à 4 × 2⁻²⁴ près ; au plus **0,0128** et **0,0135** |
| `image_sample_d`, dérivées constantes (8 λ × 8 états × 4 scènes, loin des seuils) | 115 503 pixels différents sur 786 432, dont **124** à plus de 1 ; écart max **2** |
| dont niveau le plus proche | 32 583 sur 393 216, écart max **1** (les filtres seuls, comme un LOD donné au §15.5) |
| `image_sample_d`, dérivées fines en perspective (8 états × 4 scènes) | 16 075 sur 98 304, dont **13** à plus de 1 ; écart max **2** |
| Programme `derivatives` en mode `compare` (statique et PIE) | carré sur 4 cibles et échanges en mode exact : **0 pixel différent** ; perspective sur 4 cibles : 5 098 pixels (les dérivées de u, exportées comme les 4 octets de leur float : un écart d'un ulp change un octet entier, d'où un écart max de 254) ; `image_sample_d` : 10 457 pixels (dérivées constantes) et 2 632 (fines), écart max **2** |

La place des voies dans le quad et le mode exact sont donc les mêmes que ceux de llvmpipe. L'écart des dérivées
de u ne vient pas des échanges, mais de l'**interpolation** : les deux moteurs n'interpolent pas u au bit près
(§12.6). Sur un petit triangle, les voies auxiliaires sont extrapolées loin du triangle, où 1/w s'approche de 0,
et la différence de leurs u grandit d'autant.

### 16.8 Validation

| Vérification | Résultat |
|---|---|
| Dérivées de la référence contre un modèle C++ indépendant (`RdnaDerivTest`, rastérisation par quads du modèle, mêmes permutations) : `gfx_ps_deriv` sur 3 scènes (plein écran, 40 triangles en perspective, 300 petits triangles) × 3 jeux de constantes × 4 cibles | **76 668 pixels identiques** (67 452 dérivées non nulles) |
| Mode exact : `gfx_ps_swizzle` contre le modèle | **93 034 pixels identiques** ; 25 498 lectures d'une voie inactive (0) et 8 162 valeurs gardées (DPP sans `bound_ctrl`) |
| `image_sample_d` contre le modèle (λ, niveau, filtres) : 4 scènes × 9 jeux de dérivées × 8 états | **672 120 pixels identiques** |
| Indépendance du rendu : largeur de vague, threads, tuiles, vagues compactes demandées ou non | 12 rendus identiques au premier ; un shader qui échange garde ses quads entiers |
| Refus au chargement | **11 refus** avec leur raison : DPP `row_shl`, `row_xmask`, `row_mask` et `bank_mask` partiels, `ds_swizzle` en masque de bits, `ds_bpermute`, `v_readlane`, `v_permlane16`, `v_mbcnt`, branchement après ou avant un échange ; 5 formes acceptées (`quad_perm`, avec `fi`, avec `bound_ctrl`, `ds_swizzle` en mode quad, `v_readfirstlane`) |
| Vulkan sans opérations de quad en fragment (`PS5V_GPU_NO_QUAD=1`) | dessin refusé avec son message |
| Programme x86-64 **`derivatives`** : carré puis 24 triangles en perspective sur 4 cibles, échanges en mode exact, `image_sample_d` à dérivées constantes (3 niveaux de détail × 4 états) puis fines (4 états), 3 refus (`row_shl`, branchement, `row_mask` partiel) | sortie **identique** au calcul indépendant de `scripts/x86-test-outputs.py derivatives` (5 hachages), en interprétation et en recompilation dynamique, statique et PIE ; 19 dessins dont 2 sur 4 cibles, 434 triangles, 19 découpés aux plans de la vue |
| Décodage | **28 shaders** (815 instructions) identiques à `llvm-objdump` ; liste du sous-ensemble : 5 043 instructions ; `spirv-val` valide les 3 nouveaux shaders traduits |
| **Contre-épreuves** (défaut injecté, tests relancés, défaut retiré) | C++ : **14 sur 15 détectées** — interprète : `quad_perm` lu à l'envers (6 tests en échec), `ds_swizzle` d'une voie inactive = sa valeur (4), DPP sans `bound_ctrl` qui écrit 0 (4), `image_sample_d` avec dt/dx et ds/dy échangés (3), largeur de texture pour t (3) ; référence : vagues compactes pour un shader qui échange (5) ; validation : `row_mask` partiel accepté (3), branchement accepté (3) ; SPIR-V : x et y échangés dans la place du quad (2), voies auxiliaires actives dès le début (2), `ds_swizzle` d'une voie inactive = sa valeur (2), `s_wqm_b32` sans le quad entier (2), `Grad` avec dt/dx et ds/dy échangés (2) ; Vulkan : opérations de quad non vérifiées (1). Non détectée : `Grad` avec dx et dy échangés, **équivalente** (λ prend le maximum des deux longueurs : l'échange ne change rien sans filtrage anisotrope). Python : **7 sur 7** — `bound_ctrl` ignoré, ddy sur la mauvaise voie, largeur pour t, dérivées fines → grossières, bande de garde avec 4 cibles, voies non couvertes lues comme actives, dérivées données ignorées (LOD implicite) |

Erreurs trouvées pendant la mise au point :
- **`Grad` non vérifié** : un défaut de `Grad` dans la traduction (dt/dx et ds/dy échangés) n'était vu par aucun
  test, car les écarts d'`image_sample_d` avec Vulkan étaient mesurés sans être bornés. Des bornes ont été
  ajoutées : au plus 1 au niveau le plus proche, moins de 1 % des pixels à plus de 1, au plus 16 dans le
  programme x86. Ce défaut fait monter l'écart à 243–253 et met 2 tests en échec.
- **Contre-épreuve Python sans effet** : « x·x sans arrondi en float » ne change rien, car x² est exact pour
  x ≤ 64. Elle a été remplacée par « dérivées données ignorées ».
- **Modèle C++ en écart** : avec 4 cibles, il n'y a pas de bande de garde (§12) et la référence découpe aux plans
  de la vue. Le modèle C++, qui ne découpe pas, s'écartait donc de la référence. Les scènes des tests de
  dérivées restent dans le volume de vue ; le calcul Python du programme `derivatives` découpe comme la
  référence.

### 16.9 Débit des échanges et d'`image_sample_d`

`RdnaDerivTest.Throughput` (`PS5V_SHADER_BENCH=1`, binaire Release), 400 triangles en perspective en 64 × 48 :
pour la référence, le meilleur temps d'un dessin sur au moins 0,3 s ; pour Vulkan, le meilleur de 3 dessins
après le premier.

| Shader | Ce qu'il fait | Référence, 1 thread | Référence, 4 threads | Vulkan (llvmpipe) |
|---|---|--:|--:|--:|
| `gfx_ps_deriv` | dérivées fines et grossières, 4 cibles | 43,98 ms (3,94 M pixels/s) | 44,13 ms | 9,46 ms |
| `gfx_ps_swizzle` | échanges en mode exact (`ds_swizzle`, DPP avec et sans `bound_ctrl`) | 15,15 ms (11,44 M pixels/s) | 15,16 ms | 3,31 ms |
| `gfx_ps_grad` | dérivées fines par `quad_perm`, puis `image_sample_d` | 38,95 ms (4,45 M pixels/s) | 39,08 ms | 8,22 ms |
| `gfx_ps_mip` (v0.16, pour comparer) | `image_sample`, LOD implicite | 27,30 ms (6,35 M pixels/s) | 27,50 ms | 6,00 ms |

- Une seule mesure, sur la machine de la session. Environ 173 000 fragments par dessin (débit × temps), les
  mêmes pour les 4 shaders. Le temps Vulkan compte la soumission et l'attente (`finish`).
- **4 threads sans gain** : la cible de 64 × 48 tient dans une seule tuile de 64, et les 400 triangles
  (1 200 sommets) restent sous les seuils de la première passe parallèle (§16.1). Tout le dessin tourne donc
  sur un seul thread. Le test mesure le coût des échanges, pas le parallélisme.
- `gfx_ps_grad` prend ×1,43 le temps de `gfx_ps_mip`, qui calcule des différences analogues dans
  l'échantillonneur. Llvmpipe est ×4,5 à ×4,7 plus rapide que la référence sur un thread.

### 16.10 Limites

- Échanges entre voies d'un shader de pixels limités au quad (`DPP quad_perm` sur toutes les rangées, `ds_swizzle`
  en mode quad), sans branchement dans le même shader ; `image_sample_c` refusé.
- Profondeur précoce et échanges : un pixel caché devient une voie auxiliaire dans la référence, ce que Vulkan ne
  garantit pas (§16.5).
- Dérivées de valeurs interpolées : elles suivent l'interpolation de chaque moteur. Elles sont donc à quelques
  ulps près en grand, et jusqu'à ~0,013 près sur les petits triangles (§16.7).
- Les poids barycentriques restent calculés pixel par pixel (un quotient arrondi par poids) : c'est la condition
  de l'identité au bit près.
- Vagues compactes seulement pour les shaders qui ne voient pas leurs quads ; ceux qui échantillonnent avec un
  LOD implicite paient toujours les voies auxiliaires.
