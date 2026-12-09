# Journal des changements

Format inspiré de *Keep a Changelog*. Versions selon SemVer (0.x : API instable).

## [0.17.0] — 2026-12-09 — rastérisation plus rapide, échanges dans les quads et dérivées données

### Ajouté
- **Échanges entre les voies d'un quad dans les shaders de pixels** : `DPP quad_perm` (toutes les rangées et tous
  les bancs) et `ds_swizzle_b32` en mode quad, ce que LLVM écrit pour les dérivées fines et grossières. Mode
  quad entier après `s_wqm_b32` (voies auxiliaires extrapolées) ; mode exact sinon (`ds_swizzle` d'une voie
  inactive = 0, DPP : valeur gardée sans `bound_ctrl`, 0 avec). Un tel shader garde ses quads entiers
  (`RdnaProgram::quadLanes`, `quadExchange`).
- **Refus au chargement**, avec leur raison : échanges qui traversent les quads dans un shader de pixels (DPP
  `row_*`, `row_mask` / `bank_mask` partiels, `ds_swizzle` en masque de bits, `ds_bpermute`, `v_readlane`,
  `v_permlane*`, `v_mbcnt`) et branchement dans un shader qui échange ; `v_readfirstlane_b32` reste permis.
- Traduction SPIR-V : `OpGroupNonUniformQuadBroadcast` (4 diffusions à indice constant, puis sélection par la
  permutation), EXEC initial `!HelperInvocation`, place dans le quad tirée de `FragCoord` ; capacités
  `GroupNonUniform` / `GroupNonUniformQuad`, module SPIR-V 1.3. Vulkan : instance et périphérique 1.1 quand le
  chargeur l'offre, opérations de quad en fragment vérifiées (`VkPhysicalDeviceSubgroupProperties`), dessin
  refusé sans elles ; `PS5V_GPU_NO_QUAD=1` simule leur absence.
- **`image_sample_d`** (dérivées données) : λ = ½·log2(max(|dx|², |dy|²)) en double avec la taille du niveau 0,
  puis les règles de la v0.16 ; traduit par `OpImageSampleExplicitLod` avec l'opérande `Grad`.
- Shaders écrits pour le projet `gfx_ps_deriv` (dérivées fines et grossières sur 4 cibles), `gfx_ps_swizzle`
  (échanges en mode exact) et `gfx_ps_grad` (`image_sample_d`), compilés par LLVM.
- Programme de test x86-64 **`derivatives`** et son calcul indépendant `scripts/x86-test-outputs.py derivatives`
  (rastérisation par quads, découpage aux plans de la vue, échanges, `image_sample_d`).
- Tests : `RdnaDerivTest` (modèle C++ indépendant des dérivées, du mode exact et d'`image_sample_d`, rendu
  indépendant des vagues, des threads et des tuiles, refus, débit), `RdnaDerivVulkanTest` (écart avec Vulkan,
  dessin refusé sans opérations de quad), `X86DerivativesTest` ; `RdnaMipSupport.h` partagé avec `RdnaMipTest`.
  Tests de rastérisation : arrondi sans bibliothèque C, conversion des couleurs sans branchement, rendu par
  tuiles avec une scène de 14 700 triangles (première passe sur les threads).

### Modifié
- **Rastérisation plus rapide, images inchangées au bit près** (`SoftwareGpu::drawRdnaPipeline`) :
  - quads d'une rangée bornés en entiers par les fonctions d'arête avant d'être visités ;
  - **vagues compactes** (les seuls pixels ombrés, sans voies auxiliaires) pour les shaders qui ne voient pas
    leurs quads (`setRdnaCompactWaves`) ;
  - poids des 4 voies d'un quad calculés côte à côte, par les mêmes opérations : pas de calcul de proche en
    proche, qui changerait les bits ;
  - écriture des seules cibles liées, conversion des couleurs sans branchement, arrondi au pair sans
    bibliothèque C, test de profondeur en ligne ;
  - **première passe sur plusieurs threads** (vagues de sommets, séries de triangles remises dans l'ordre,
    répartition en tuiles par bandes) ;
  - `-ffp-contract=off` sur `ps5v_gpu`.
- Décodage comparé à `llvm-objdump` et `spirv-val` : 28 shaders ; liste du sous-ensemble de 5 043 instructions.
- 316 tests CTest (311 exécutés, les 5 mesures de débit sautées sauf `PS5V_SHADER_BENCH=1`), réussis en Debug,
  Release et avec l'interface ; compilation MinGW sans avertissement.
- `RdnaDerivTest.Throughput` crée ses cibles avant de dessiner : les moteurs reçoivent des dessins déjà
  validés, et le test appelait Vulkan sans elles (plantage dans llvmpipe).

### Mesuré
- **Gain** (meilleur de 3 passes alternées contre le binaire de la v0.16, images identiques) : ×1,23 à
  ×1,93 par dessin en 64 × 48 et ×1,27 à ×1,76 en 1280 × 720 sur un thread ; ×1,53 à ×2,20 et ×1,21 à ×1,63
  sur 4 threads ; texture à 5 niveaux, qui garde ses voies auxiliaires : ×1,13 à ×1,61. Totaux des 9 dessins :
  ×1,32 à ×1,99. callgrind en 1280 × 720 : −23 % et −19 % d'instructions, −34 à −35 % hors interprète ;
  l'interprète pèse maintenant 56 à 64 % des instructions.
- **Écart avec llvmpipe** :
  - identiques au bit près : les dérivées fines de f (24 768 pixels), les échanges en mode exact (9 368 pixels),
    le carré et les échanges du programme `derivatives` en mode `compare` ;
  - dérivées de u interpolé : identiques en plein écran, à 39 × 2⁻²⁴ près sur de grands triangles en
    perspective, jusqu'à 0,013 sur de petits triangles (voies auxiliaires extrapolées loin du triangle, où l'écart
    d'interpolation grandit) ;
  - `image_sample_d` : écart max 1 au niveau le plus proche, 2 en linéaire entre niveaux.
- **Débit** (`RdnaDerivTest.Throughput`, 400 triangles en perspective en 64 × 48, environ 173 000
  fragments) : `gfx_ps_deriv` 44,0 ms, `gfx_ps_swizzle` 15,2 ms, `gfx_ps_grad` 39,0 ms contre 27,3 ms pour
  `gfx_ps_mip` (LOD implicite) ; llvmpipe ×4,5 à ×4,7 plus rapide ; 4 threads sans gain sur une cible d'une
  seule tuile.
- **Contre-épreuves** :
  - C++ : 14 sur 15 détectées ; la quinzième (dx et dy échangés dans `Grad`) est équivalente, car λ prend le
    maximum des deux longueurs ;
  - Python : 7 sur 7 détectées ;
  - un défaut de `Grad` dans la traduction n'était d'abord vu par aucun test ; des bornes sur l'écart
    d'`image_sample_d` avec Vulkan ont été ajoutées, et il met maintenant 2 tests en échec.

### Limites
- Échanges limités au quad, sans branchement dans le même shader ; `image_sample_c` (comparaison de
  profondeur) non fait, refusé au décodage.
- Profondeur précoce et échanges : un pixel caché devient une voie auxiliaire dans la référence, ce que Vulkan
  ne garantit pas (les tests n'échangent pas avec un test de profondeur).
- Les shaders qui échantillonnent avec un LOD implicite paient toujours les voies auxiliaires.
- Aucun logiciel PS5 n'est exécuté ; rien n'est vérifié sur un vrai GPU RDNA 2.

## [0.16.0] — 2026-12-07 — quads 2 × 2, mipmaps et interprète pré-décodé

### Ajouté
- **Interprète pré-décodé** (`RdnaProgram::fast`) : au chargement, les instructions vectorielles les plus
  fréquentes (déplacements, arithmétique f32, conversions, entiers, décalages, comparaisons f32 / i32 / u32,
  `v_cmpx`, `v_interp_*`) reçoivent leurs sources résolues et leurs modificateurs ; elles sont exécutées pour
  les 32 voies d'un coup, avec les opérations du chemin générique dans le même ordre (dénormaux, `omod`,
  `clamp`). Les autres instructions gardent le chemin générique. Une table vide redonne le chemin de la v0.15.
- **Quads 2 × 2 dans le rendu de référence** : rastérisation par quads alignés, fonctions d'arête avancées par
  pas entiers (mêmes valeurs que l'évaluation directe) ; les vagues de pixels prennent des quads entiers
  (voies 4q à 4q + 3), avec des **voies auxiliaires** inactives jusqu'à `s_wqm_b32` et dont les exports sont
  ignorés ; un quad sans pixel vivant n'est pas lancé ; compteur `rdnaHelperLanes`. Tuiles de côté pair.
- **Mipmaps** : jusqu'à 16 niveaux empilés dans une surface (convention du projet, gpu-rdna.md §15.2) ;
  **niveau de détail implicite** d'`image_sample` calculé sur chaque quad (dérivées grossières, `log2` en
  double) ; filtrage au niveau le plus proche (seuils de la spécification Vulkan) ou linéaire entre niveaux ;
  **`image_sample_b`** (biais par voie, borné à ±16) ; `image_sample_l` / `_lz` sur tous les niveaux.
- **Mot de texture** des paquets `DRAW_RDNA*` : bit 13 = linéaire entre niveaux, bits 17..14 = niveaux − 1 ;
  refus : chaîne qui ne remplit pas exactement la surface, plus de ⌊log2(max(L, H))⌋ + 1 niveaux, bits
  31..18 non nuls. Les mots des v0.14 et v0.15 gardent leur sens.
- Vulkan : `VkImage` à plusieurs niveaux par (surface, niveaux), recopiée depuis les niveaux empilés à chaque
  dessin ; `mipmapMode` et `maxLod` dans le `VkSampler` ; `image_sample_b` traduit par `ImplicitLod` avec
  l'opérande `Bias`.
- Shaders écrits pour le projet `gfx_ps_mip` (`image_sample` de coordonnées interpolées) et `gfx_ps_mip_bias`
  (`image_sample_b`), compilés par LLVM.
- Programme de test x86-64 **`mipmaps`** (2 textures de 6 et 5 niveaux, 4 niveaux de détail constants × 8
  états, triangles en perspective avec LOD implicite, biais et LOD donné, carré aux seuils exacts du niveau le
  plus proche, 3 refus) et son calcul indépendant
  `scripts/x86-test-outputs.py mipmaps`.
- Tests : quads contre la rastérisation par pixel, voies auxiliaires et `s_wqm_b32`, chaîne de niveaux,
  échantillonnage à niveaux contre un modèle C++, seuils du niveau le plus proche, écart avec llvmpipe, refus,
  chemin pré-décodé contre chemin générique (dessins, programmes aléatoires, interpolation aléatoire).

### Modifié
- Mesure de débit (`Rdna3dTest.ReferenceThroughput`) : chemin générique et pré-décodé, 9 dessins (texture à
  5 niveaux ajoutée), fragments par vague et part de voies auxiliaires.
- Décodage comparé à `llvm-objdump` et `spirv-val` : 25 shaders (les deux nouveaux compris).
- `.gitignore` : fichiers compilés de Python (un `.pyc` versionné par erreur en a été retiré).
- 303 tests CTest (299 exécutés, les 4 mesures de débit sautées sauf `PS5V_SHADER_BENCH=1`), réussis en Debug,
  Release et avec l'interface ; compilation MinGW sans avertissement.

### Mesuré
- **Gain du pré-décodage** (même binaire, chemin générique contre pré-décodé, meilleur de 3 passes, machine à
  4 threads matériels) : **×1,19 à ×1,44** sur un thread en 64 × 48, **×1,23 à ×1,72** en 1280 × 720 (×1,20 à
  ×1,46 et ×1,18 à ×1,66 sur 4 threads) ; images identiques au bit près (36 dessins, 9 828 864 pixels).
  callgrind, dessin couleur-profondeur 1280 × 720 : −43 % d'instructions dans les vagues de pixels, −26 % sur
  le dessin entier.
- **Coût des quads** (contre le binaire d'avant les quads) : 30 à 47 % de voies auxiliaires et ×1,14 à ×1,41 du
  temps en 64 × 48 (petits triangles) ; 2,6 à 6,5 % et ×0,83 à ×1,04 du temps en 1280 × 720, après la
  rastérisation par pas entiers (la première version des quads coûtait +15 % d'instructions sur un dessin
  1280 × 720).
- **Écart avec llvmpipe** : niveau le plus proche identique sauf aux seuils exacts k + 0,5 (1 120 pixels sur
  2 758 656), où llvmpipe prend le niveau le plus grossier à 1,5, 3,5 et 5,5 ; position entre niveaux à 0,047
  de λ au plus (0,030 en moyenne) ; couleurs : 11 au plus sur `gfx_ps_sample`, 12 sur `gfx_ps_mip`, 1 avec un
  LOD donné ; écarts plus grands (171 à 233) près des seuils et en miroir sur les plus petits niveaux.
- llvmpipe reste 2,0 à 4,5 fois plus rapide que la référence sur 4 threads en 1280 × 720.
- Contre-épreuves : 11 sur le pré-décodage, 9 en C++ et 5 en Python sur les quads et les mipmaps, toutes
  détectées ; une contre-épreuve Python d'abord manquée (niveau ⌊d + 0,5⌋) a fait ajouter au programme
  `mipmaps` un carré aux seuils exacts.

### Limites
- Pas de `DPP quad_perm` ni d'autre échange entre les voies d'un quad dans un shader de pixels, pas de
  dérivées explicites (`image_sample_d` refusé) : les dérivées ne servent qu'au niveau de détail.
- Niveau de détail défini par le projet (dérivées grossières, `log2` exact) : différent de llvmpipe près des
  seuils entre niveaux ; ni anisotrope, ni comparaison, ni `minLod` / `maxLod` / biais propres à
  l'échantillonneur ; pas de génération de mipmaps (le programme invité calcule ses niveaux).
- Aucun logiciel PS5 n'est exécuté ; rien n'est vérifié sur un vrai GPU RDNA 2.

## [0.15.0] — 2026-12-06 — rendu de référence par tuiles et échantillonnage des textures

### Ajouté
- **Rendu de référence par tuiles** (`SoftwareGpu::drawRdnaPipeline`) : sommets, découpage et faces sur un
  thread, puis les sous-triangles rangés par tuiles d'écran (64 pixels par défaut, 8 à 1024) et les tuiles
  dessinées par plusieurs threads hôtes (par défaut les threads matériels, au plus 8), chaque tuile dans
  l'ordre du dessin. Les vagues de pixels regroupent les fragments de plusieurs sous-triangles tant qu'aucun
  pixel ne revient. Images, profondeur et compteurs **identiques au bit près** quel que soit le nombre de
  threads ou la taille des tuiles ; une erreur de vague est signalée dans tous les cas. Réglages `setRdnaThreads`, `setRdnaTileSize`,
  `setRdnaGatherWaves` ; compteur `rdnaPixelWaves`.
- **Échantillonnage des textures** : `image_sample` (LOD implicite, avec `s_wqm_b32`), `image_sample_l`,
  `image_sample_lz` (adresses NSA comprises), 2D, filtre au plus proche ou bilinéaire, adressage répétition,
  bord ou miroir en u et en v, un seul niveau. Définition exacte du projet (gpu-rdna.md §13.3), appliquée à
  l'identique par la traduction (un `VkSampler` par état, ensemble 0, liaisons 4 à 7).
- **Mot de texture** des paquets `DRAW_RDNA*` : bits 12..8 = échantillonneur de l'emplacement (bit 8
  bilinéaire, 10..9 adressage de u, 12..11 de v) ; adressage 3 et bits 31..13 refusés. Les mots de la v0.14
  gardent leur sens.
- Vérifications au chargement : échantillonnage et `s_wqm_b32` réservés aux shaders de pixels à export ;
  ressource à `s[8k]`, échantillonneur à `s[8k+4]` ; registres lus comme ressource ou échantillonneur jamais
  écrits par le programme (y compris par la retenue d'une instruction VOP3B).
- Shaders écrits pour le projet `gfx_ps_sample` (coordonnées depuis la position du pixel) et
  `gfx_ps_sample_uv` (deux textures, deux échantillonneurs, `image_sample_l` et `_lz`), compilés par LLVM.
- Programme de test x86-64 **`sampling`** (18 états × 5 jeux de coordonnées, triangles en perspective,
  4 refus) et son calcul indépendant `scripts/x86-test-outputs.py sampling`.
- Tests : rendu par tuiles contre la définition d'un thread (100 images), erreur d'une vague, échantillonnage
  contre un modèle C++, écart avec llvmpipe, `s_wqm_b32` seul, refus.

### Modifié
- Mesure de débit (`Rdna3dTest.ReferenceThroughput`) : 1 à 4 threads, vagues regroupées ou par
  sous-triangle, meilleur dessin sur 3 tours entrelacés (la machine de mesure est partagée).
- Décodage comparé à `llvm-objdump` et `spirv-val` : 23 shaders (les deux nouveaux compris).
- Rendu de référence RDNA 2 : tableaux du dessin (sommets, triangles, sous-triangles, tuiles, fragments)
  gardés d'un dessin à l'autre. Réalloués à chaque dessin, ils rendaient la v0.15 jusqu'à 1,47 × plus lente
  que la v0.14 en 64 × 48, pour presque le même nombre d'instructions (callgrind).

### Mesuré
- **Débit du rendu de référence** (meilleur dessin, 3 passes alternées avec la v0.14, machine à 4 threads
  matériels) : de 1 à 4 threads, **×3,38 à ×3,98** en 1280 × 720 ; ×1,00 à ×1,03 en 64 × 48 (une seule tuile
  de 64 pixels, donc un seul thread). Sur 4 threads, **×3,72 à ×4,60** plus rapide que la v0.14 en
  1280 × 720 et ×1,02 à ×1,12 en 64 × 48. Vagues regroupées : 23 à 31 fragments par vague au lieu de 8,6 à 22
  en 64 × 48 (gain ×1,02 à ×1,18 sur un thread), sans effet en 1280 × 720. llvmpipe reste 2,8 à 6,4 fois
  plus rapide que la référence sur 4 threads en 1280 × 720.
- **Écart avec l'échantillonneur de llvmpipe** : au plus proche, **0** pixel différent sauf en répétition
  miroir exactement sur les bords des texels (llvmpipe réfléchit la coordonnée, la référence l'indice entier :
  7 722 pixels sur 15 360) ; bilinéaire à **±1** (19 338 pixels sur 110 592) ; centres des texels exacts ;
  coordonnées interpolées en perspective : ±1 (6 845 pixels sur 55 296).
- 21 contre-épreuves (6 sur les tuiles, 15 sur l'échantillonnage) : toutes détectées.

### Limites
- Un seul niveau de texture (ni mipmaps, ni anisotrope, ni comparaison, ni biais, ni dérivées données),
  RGBA8 2D ; échantillonneur fixé par le dessin.
- Accélération seulement sur les grandes cibles : en 64 × 48, une seule tuile de 64 pixels, donc un seul
  thread ; la première passe (sommets, découpage, faces) reste sur un thread à toutes les tailles.
- Aucun logiciel PS5 n'est exécuté ; rien n'est vérifié sur un vrai GPU RDNA 2.

## [0.14.0] — 2026-12-04 — faces, bande de garde, cibles multiples et profondeur écrite par le shader

### Ajouté
- **Rejet et découpage en x et y** dans le rendu de référence : un triangle dont les trois sommets sont hors
  d'un même plan du volume de vue est rejeté ; les autres sont découpés contre `z ≥ 0`, `w − z ≥ 0`, puis
  contre la **bande de garde** (±2w) quand le dessin n'a pas de profondeur et une seule cible, contre les
  plans de la vue sinon. Cette règle est celle de llvmpipe (Mesa, `check_linear_rasterizer`) : sur RDNA 2,
  la bande de garde est choisie par le pilote ; la référence prend celle de llvmpipe pour pouvoir comparer
  les comptes.
- **Élimination des faces** (bits d'état 9, 10 et 11 : faces avant, faces arrière, face avant horaire) pour
  `DRAW_RDNA_3D` et le nouveau paquet, sur les sous-triangles après découpage, l'orientation calculée comme
  llvmpipe sur les coordonnées de fenêtre en float ; compteur « éliminés » dans le rapport et `ps5v-cli`.
- Paquet **`DRAW_RDNA_MRT`** (`0x11`, 31 mots) : **8 cibles de couleur** (`exp mrt0`–`mrt7`), refus
  explicites (aucune cible, cibles confondues ou de tailles différentes, cible liée non exportée...).
- **Profondeur écrite par le shader** (`exp mrtz`, canal x) : test de profondeur après le shader, NaN → 0,
  bornée à [0, 1] ; Vulkan : `FragDepth` (`NClamp`) et `DepthReplacing`.
- Vulkan : passe de rendu et framebuffer par ensemble de cibles, `cullMode` / `frontFace` dans l'état du
  pipeline.
- Shaders écrits pour le projet `gfx_ps_gbuffer` (3 cibles, `mrtz` de −0,25 à 1,25 et NaN là où alpha < 0,75)
  et `gfx_ps_mrt8` (8 cibles), compilés par LLVM.
- Programme de test x86-64 **`gbuffer`** (12 parallélépipèdes, 5 dessins, 5 refus) et son calcul
  indépendant `scripts/x86-test-outputs.py gbuffer`.
- **Mesure de débit** du rendu de référence (`Rdna3dTest.ReferenceThroughput`, `PS5V_SHADER_BENCH=1`) et
  compteur de pixels ombrés (`SoftwareGpu::rdnaFragments`).
- `ps5v-cli` affiche les dessins `DRAW_RDNA_MRT` et ceux avec élimination des faces.

### Modifié
- `graphics` (v0.12), image « perspective libre » : des triangles au-delà de la bande de garde sont
  maintenant découpés (sortie recalculée par le script Python, qui découpe aussi).
- `scene3d` (v0.13) : ses comptes de découpage changent (304 triangles : 137 entiers, 99 découpés → 161,
  68 rejetés) et égalent ceux de Vulkan.

### Mesuré (Vulkan = llvmpipe)
- Primitives en sortie du découpage **égales** à celles de Vulkan **partout** (1 998 triangles autour du
  volume de vue, derrière la caméra, au-delà de la bande de garde) : 466 dessins sur 466 sans élimination,
  495 sur 495 avec (llvmpipe ne compte pas les faces éliminées quand un sommet du dessin sort du volume de
  vue, et les compte sinon : mesuré, appliqué par les tests).
- Référence **identique** au modèle C++ (cubes dans les 4 modes d'élimination ; 8 cibles et `mrtz` :
  294 912 pixels, 652 profondeurs NaN et 538 hors de [0, 1]) et au calcul Python de `gbuffer`.
- Vulkan contre référence : couleurs à ±2 sur toutes les cibles ; profondeur de `mrtz` à 0,0051 au plus ;
  cubes avec élimination : 3 pixels à 82 d'écart, tous expliqués par la profondeur des positions non
  accrochées (deux faces qui se croisent).
- **Débit du rendu de référence** (un thread, Xeon 2,3 GHz) : 3,6 à 7,4 M pixels ombrés/s à 1280 × 720
  (166 à 654 ms par dessin), llvmpipe 11 à 24 fois plus rapide ; 71 % des instructions dans l'interprétation
  des shaders de pixels (callgrind).
- 8 contre-épreuves (sens des faces, bande de garde, cibles échangées dans la référence et dans Vulkan,
  test avant le shader, `mrtz` non bornée, NaN → 1, `FragDepth` sans bornage) : toutes détectées.

### Limites
- Bande de garde prise à llvmpipe, pas au matériel ; NaN → 0 pour `mrtz` choisi par le projet.
- Toute cible liée doit être exportée ; un seul mélange pour toutes les cibles ; ni stencil, ni masque
  d'écriture, ni multi-échantillonnage ; rendu de référence sur un thread.
- Aucun logiciel PS5 n'est exécuté ; rien n'est vérifié sur un vrai GPU RDNA 2.

## [0.13.0] — 2026-12-03 — scènes 3D sur le pipeline RDNA 2 : découpage, indices, profondeur, mélange

### Ajouté
- Paquet **`DRAW_RDNA_3D`** (`0x10`, 24 mots) : tampon d'**indices** 16 ou 32 bits (surface, décalage
  aligné), surface de **profondeur** (`float32` par pixel), état (test, écriture, comparaison numérotée comme
  `VkCompareOp`, **mélange**) ; 17 refus explicites testés (états inconnus, tailles, surfaces confondues,
  alignement, débordement des indices...).
- **Découpage** des triangles contre les plans proche (`z ≥ 0`) et lointain (`w − z ≥ 0`) dans le rendu de
  référence, au lieu du rejet : Sutherland–Hodgman, point d'une arête calculé depuis son sommet intérieur
  (deux triangles qui partagent une arête la coupent au même point), polygone dessiné en éventail,
  barycentriques composées avec les poids du découpage ; `DRAW_RDNA` en profite aussi. Compteurs dans le
  rapport et dans `ps5v-cli` (entiers, découpés, produits, rejetés, écartés).
- **Profondeur** `z/w` interpolée sans perspective sur les positions accrochées, testée avant le shader de
  pixels, écrite pour les pixels qui exportent `mrt0` ; **mélange** sur les octets (alpha source, arrondi au
  plus proche).
- **Vulkan** : indices lus par le shader de sommets (image de stockage), image `D32_SFLOAT` par surface de
  profondeur (copiée avant et après le dessin), passe de rendu avec profondeur, mélange
  `SRC_ALPHA` / `ONE_MINUS_SRC_ALPHA`, **statistiques de découpage** du pipeline (`CLIPPING_INVOCATIONS` /
  `CLIPPING_PRIMITIVES`) quand l'appareil les a.
- Mode `compare` : les surfaces de profondeur sont comparées en float (ulp et valeur absolue), comptées à
  part.
- Programme de test x86-64 **`scene3d`** : 3 caméras sur une scène qui traverse les plans proche et lointain
  (16 triangles libres, grille indexée en 16 bits, 8 triangles transparents indexés en 32 bits), un
  `DRAW_RDNA` découpé, 6 refus ; sortie recalculée indépendamment par `scripts/x86-test-outputs.py scene3d`
  (qui affiche aussi les comptes de découpage).

### Mesuré (Vulkan = llvmpipe)
- Référence **identique** à un modèle C++ des règles (424 triangles : 253 entiers, 116 découpés → 174,
  55 rejetés ; 117 fragments cachés, 617 pixels mélangés, 8 comparaisons) et au calcul Python de `scene3d`
  (couleur et profondeur des 3 images ; 304 triangles : 175 entiers, 76 découpés → 118, 53 rejetés).
- Couleur Vulkan : 518 pixels différents sur 6 471 dessinés (1 de plus de 1, écart max 2) dans les scènes des
  tests ; 78 à 138 pixels à ±1 par image de `scene3d`.
- **Écart de profondeur** : 547 ulp en moyenne (14 085 au plus) contre la référence, mais **1,57 ulp** (29 au
  plus) contre un modèle qui interpole sur les positions non accrochées : llvmpipe n'accroche pas la
  profondeur à la grille de sous-pixel. Dans `scene3d`, 0,00039 au plus en valeur absolue.
- **Triangles découpés** : dans le cône de vue, primitives en sortie du découpage de Vulkan égales à celles de
  la référence, 200 sur 200 triangle par triangle ; hors du cône, Vulkan découpe aussi en x et y (298 en
  sortie pour `scene3d`, contre 293 sous-triangles pour la référence).
- Contre-épreuves (défaut injecté puis retiré) : intersection depuis le mauvais sommet, plan proche
  `z + w ≥ 0`, mélange tronqué, `<` devenu `≤`, décalage des indices ignoré par Vulkan : chacune fait échouer
  1 à 7 tests.

### Non vérifié
- x et y non découpés par la référence ; profondeur interpolée sur les positions accrochées (choix du
  projet) ; rien n'est vérifié sur un vrai GPU RDNA 2 ; GPU réels ; Windows.

## [0.12.0] — 2026-12-02 — pipeline graphique RDNA 2 : sommets, interpolation, exports

### Ajouté
- **Pipeline graphique RDNA 2 (gfx1030)** sur des shaders écrits pour le projet en LLVM IR
  (`tests/rdna/gfx_*.ll` : 2 de sommets, 4 de pixels) et compilés par le backend AMDGPU de LLVM — ce ne sont
  pas des shaders PS5 :
  - sous-ensemble porté à **322 instructions** : `v_interp_p1_f32`, `v_interp_p2_f32`, `v_interp_mov_f32`,
    `exp` (`pos0`, `param0`–`param7`, `mrt0`, `null`, `done`, `vm`) ; export compressé, `pos1`–`3`, `mrtz`,
    `mrt1`–`7`, interpolation 16 bits et forme VOP3 refusés avec leur raison ;
  - **shaders de sommets** qui lisent leurs sommets dans des tampons (`buffer_load`, `s_buffer_load`) et
    exportent position et paramètres ; **shaders de pixels** qui interpolent (`PERSP_CENTER`,
    `LINEAR_CENTER`, `POS_X/Y_FLOAT`, registres dans l'ordre de `SPI_PS_INPUT_ADDR`) et exportent leur
    couleur par `exp mrt0`, au lieu de la convention de sortie de la v0.10 (conservée pour `LOAD_RDNA`) ;
  - **rendu de référence** : fenêtre, accrochage à **1/256 de pixel**, règle haut-gauche, barycentriques à
    correction de perspective en double ; interpolation `fma(P10, i, P0)` puis `fma(P20, j, ·)` ;
  - **traduction Vulkan** sans `VK_KHR_fragment_shader_barycentric` (absent de llvmpipe) : chaque sommet
    Vulkan exécute le shader RDNA des trois sommets de son triangle et transmet leurs paramètres en `flat`,
    avec des barycentriques interpolées par Vulkan.
- Paquets **`LOAD_RDNA_VS`** (`0x0D`), **`LOAD_RDNA_PS`** (`0x0E`), **`DRAW_RDNA`** (`0x0F`) ; `ps5v-cli`
  affiche les dessins ; le rapport de comparaison garde l'écart de chaque soumission.
- Programme de test x86-64 **`graphics`** : 9 rendus (couleur, texture × couleur, damier en interpolation
  linéaire avec la position, bits de l'interpolation, 5 images en perspective libre), 4 refus ; sortie
  recalculée indépendamment par `scripts/x86-test-outputs.py graphics` (rastériseur, barycentriques, FMA
  exacte en fractions).

### Mesuré (Vulkan = llvmpipe)
- Décodage identique à `llvm-objdump` : 4 778 instructions du sous-ensemble + 584 des 19 shaders ; 29
  encodages refusés.
- Couverture Vulkan identique à la référence dans toutes les scènes (perspective libre comprise) ; couleurs :
  0 pixel différent à w = 1, ±1 sur quelques pixels en perspective (texture en perspective libre : un texel
  voisin sur 39 pixels sur 3 630).
- Écart d'interpolation (bits du flottant interpolé) : 1,46 ulp en moyenne (13 au plus) à w = 1, 2,17 ulp
  (81 au plus) en perspective sur la grille, 1 096 ulp en moyenne en perspective libre.
- Programme `graphics` en mode `compare` : 3 rendus identiques, bits de l'interpolation 1 082 pixels sur
  3 072 (voulu), perspective libre 4 à 22 pixels à ±1 par image.

### Corrigé
- Interprète RDNA 2 : `s_buffer_load` pouvait écraser son propre descripteur avant d'avoir tout lu (valeurs
  désormais lues avant écriture ; concerne aussi les shaders de calcul).
- Rendu de référence : avec la grille de 1/16 de pixel de la v0.8, la couverture en perspective libre
  différait de Vulkan ; le pipeline RDNA 2 accroche à 1/256 (8 bits, ceux de llvmpipe).

### Non vérifié
- Interpolation et arrondis choisis par le projet, pas vérifiés sur un vrai GPU RDNA 2 ; pas de découpage ;
  GPU réels ; Windows.

## [0.11.0] — 2026-12-01 — shaders de calcul RDNA 2 : mémoire, barrières, opérations entre voies

### Ajouté
- **Shaders de calcul RDNA 2 (gfx1030)** écrits pour le projet en LLVM IR (`tests/rdna/cs_*.ll`, `amdgpu_cs`)
  et compilés par le backend AMDGPU libre de LLVM — ce ne sont pas des shaders PS5 :
  - sous-ensemble porté à **318 instructions** : `s_buffer_load_*`, tampons bruts (`buffer_load` / `store` /
    `atomic_*`), LDS (`ds_read` / `write` / `read2` / `write2` / atomiques), `s_barrier`, `s_waitcnt_*cnt`,
    **DPP16**, `v_readlane`, `v_writelane`, `v_mbcnt_*`, `v_permlane(x)16`, `ds_bpermute_b32`,
    `ds_swizzle_b32` ; tout le reste refusé avec sa raison (DPP8, SDWA, tampons indexés ou formatés, GDS,
    mémoire par adresse...) ;
  - **interprète** par groupes de vagues : barrières entre vagues, LDS, tampons sur les surfaces, opérations
    entre voies sur la vague complète ;
  - **traduction en shaders de calcul Vulkan** : modèle « voie » (une vague d'une voie par invocation, phases
    séparées par des barrières en flot uniforme) et modèle « vague » (groupe d'une vague : votes et échanges
    entre voies en mémoire partagée) ; surfaces liées comme images de stockage `R32_UINT`.
- Paquets **`LOAD_RDNA_CS`** (`0x0B`) et **`DISPATCH_RDNA`** (`0x0C`) ; `ps5v-cli` affiche les lancements.
- Programme de test x86-64 **`compute`** : 6 shaders de calcul, 45 lancements (dont 40 pas d'équation de la
  chaleur dans une soumission), 4 refus ; sortie recalculée indépendamment par
  `scripts/x86-test-outputs.py compute` à partir des sources LLVM IR (FMA exacte en fractions).

### Mesuré (Vulkan = llvmpipe, Xeon 2,3 GHz, 4 threads)
- Décodage identique à `llvm-objdump` : 4 586 instructions du sous-ensemble étendu + 462 des 13 shaders ;
  24 encodages refusés.
- 6 shaders de calcul : interprète identique aux modèles de leurs sources ; Vulkan identique à l'interprète
  (87 396 mots) ; 1 000 programmes aléatoires par catégorie en vagues de calcul (192 000 voies chacune) identiques à Vulkan ; programme `compute` : 222 096 mots, 0 différent.
- Débit : interprète 1,1 à 7 M fils/s, Vulkan 12 à 49 M fils/s.

### Corrigé
- Traduction de calcul : condition de la boucle de mise à 0 de la LDS placée après `OpLoopMerge` (SPIR-V
  invalide, trouvé par `spirv-val`).
- Générateur de programmes RDNA aléatoires : en mode calcul, les masques de voies sont repliés en entier
  (le générateur de la v0.10 ne relisait que le bit de sa voie et ne pouvait pas voir une erreur de vote).

### Non vérifié
- Sémantique RDNA 2 sur un vrai GPU ; sous-groupes Vulkan de 32 voies (non écrits) ; GPU réels ; Windows.

## [0.10.0] — 2026-11-28 — branches et boucles des shaders, sous-ensemble de l'ISA RDNA 2

### Ajouté
- **Branches et boucles des shaders PVS** : `IF` / `ELSE` / `ENDIF`, `LOOP n` / `BREAK` / `ENDLOOP`, imbriqués
  jusqu'à 8 niveaux ; pire cas (2²⁰ instructions par pixel) vérifié au chargement ; 16 constructions mal
  formées refusées avec leur raison. Traduction en **flot de contrôle structuré SPIR-V** (`OpSelectionMerge`,
  `OpLoopMerge`), registres en variables de fonction.
- **Sous-ensemble de l'ISA RDNA 2 publiée par AMD (gfx1030)**, 257 instructions (scalaires, vectorielles,
  VOP3 / VOP3B, comparaisons, branchements, `image_load`), sur des **shaders écrits pour le projet** en LLVM IR
  (`tests/rdna/*.ll`) et compilés par le **backend AMDGPU libre de LLVM** — ce ne sont pas des shaders PS5 :
  - opcodes relevés avec `llvm-mc` (`scripts/rdna-opcodes.py`), références `llvm-objdump` versionnées
    (`scripts/rdna-references.py`) ;
  - **décodeur** et désassembleur dans la syntaxe de `llvm-objdump`, refus explicite de tout le reste
    (mémoire, opérations entre voies, 16 / 64 bits, wave64…) ;
  - **interprète de référence** par vagues de 32 voies (EXEC, VCC, SCC, M0, `FLOAT_MODE`) ;
  - **traduction en SPIR-V** : une voie par invocation, blocs de base répartis par `OpSwitch` dans une boucle,
    vidage des dénormaux explicite, conversion UNORM exacte (table), **multiplication-addition fusionnée
    exacte en doubles** quand le GPU les a (`shaderFloat64`, activé à la création du périphérique).
- Paquet **`LOAD_RDNA`** (`0x0A`) ; `ps5v-cli` affiche les programmes RDNA chargés et le mode de la FMA.
- Programme de test x86-64 **`rdna`** : Mandelbrot et PGCD en PVS avec boucles, les 7 shaders RDNA 2, une
  animation de 24 images, 3 refus ; sortie recalculée indépendamment par `scripts/x86-test-outputs.py rdna` à
  partir des **sources LLVM IR** (float32 émulé exactement). Documentation : `docs/gpu-rdna.md`.

### Mesuré (Vulkan = llvmpipe, Xeon 2,3 GHz, 4 threads)
- Décodage identique à `llvm-objdump` : 3 387 instructions du sous-ensemble + 249 des shaders ; 15 encodages
  hors sous-ensemble refusés.
- Les 7 shaders compilés : identiques au modèle de leur source, mêmes images en vagues de 1, 7 et 32 voies,
  Vulkan identique à l'interprète.
- Programmes PVS aléatoires avec branches et boucles, 1 000 par catégorie : entiers et flottants exacts
  **identiques** (6,1 M pixels chacun, 2 230 et 2 351 IF / LOOP) ; avec FDIV, FSQRT et interpolation, 10 363
  pixels différents (163 programmes), mesurés. Programmes RDNA 2 aléatoires, 1 000 par catégorie : entiers
  (151 instructions différentes) et flottants exacts (192) **identiques** ; avec `v_rcp` / `v_rsq` /
  `v_sqrt` et l'interpolation, 1 216 172 pixels différents (638 programmes), mesurés.
- Conversion UNORM8 de llvmpipe : `c × (1/255)`, à 1 ulp de `c / 255` pour 126 des 256 valeurs ; `Fma` de
  llvmpipe : deux arrondis (31 % des résultats différents du fusionné) ; signe des zéros non conservé.
- Débit : shaders RDNA 2 11 à 173 M pixels/s sur Vulkan, 0,8 à 4,5 M pixels/s pour l'interprète.

### Corrigé
- Traduction PVS : la taille d'une texture lue d'abord dans une branche ne dominait pas sa lecture après la
  branche (SPIR-V invalide, Vulkan rendait 0) ; trouvée par les programmes aléatoires et `spirv-val`.
- Générateur de programmes aléatoires de la v0.9 : un registre réécrit avec un autre type dans un bloc REP
  pouvait être relu avec le mauvais type à la répétition suivante (sans effet constaté sur les résultats).
- RDNA 2, interprète **et** traduction : `s_bfe_*` / `v_bfe_*` rendaient 0 quand le champ dépassait le bit 31
  (au lieu des bits restants, étendus en signe pour `_i32`) ; trouvé par la campagne de 1 000 programmes
  aléatoires, cas limites ajoutés (concordants avec l'évaluation constante de LLVM 18 quand elle s'applique).
- Comparaison des programmes PVS aléatoires flottants : le repli des registres dans la couleur gardait le
  signe des zéros, que Vulkan ne conserve pas (4 programmes sur 1 000 avec branches et boucles rendaient
  `−0` en référence et `+0` sur llvmpipe) ; `±0` et NaN sont désormais ramenés à 0 par un test entier exact.

### Non vérifié
- Sémantique RDNA 2 sur un vrai GPU RDNA 2 ; GPU réels (NVIDIA, AMD, Intel) ; exécution sous Windows.

## [0.9.0] — 2026-11-28 — shaders de pixels programmables expérimentaux

### Ajouté
- **Jeu d'instructions de shader PVS**, **inventé pour le projet** (ce n'est pas l'ISA du GPU de la PS5) :
  32 registres de 32 bits, opérations entières et flottantes, lecture de textures (au plus proche, avec
  répétition), DISCARD, sortie entière ou flottante, blocs `REP` déroulés ; validation avec refus explicite
  (raison et numéro d'instruction). `src/gpu/ShaderIsa.h`, `ShaderProgram.cpp`.
- **Interprète de référence** sur le processeur, qui définit la sémantique (cas limites spécifiés : division
  par 0, décalages, NaN, bornes de conversion, arrondi pair de la sortie).
- **Traduction en SPIR-V** écrite directement en mots SPIR-V 1.0 (aucun compilateur à l'exécution), opérations
  flottantes sans fusion (`NoContraction`) ; un pipeline Vulkan par programme, textures en images échantillonnées,
  constantes en *push constants*. `src/gpu/SpirvShader.cpp`.
- **Paquets LOAD_PROGRAM, DRAW_PROGRAM, PRESENT** (0x07–0x09) : 16 programmes, 4 emplacements de texture
  (n'importe quelle surface), 8 constantes ; refus explicites (programme non chargé ou invalide, texture
  inexistante, surface lue et dessinée à la fois).
- **Affichage** : vue « Écran » en direct dans la page Analyse x86-64 (image, surface, images par seconde ; case
  « 60 images/s » qui rythme PRESENT) ; `ps5v-cli x86run --gpu-frames DIR` enregistre chaque image présentée ;
  statistiques des shaders dans la sortie.
- Mode `compare` : une surface reçoit l'étiquette **flottante** quand un programme flottant y dessine (ou par
  copie / texture) ; ses écarts sont mesurés à part (`maxDifferenceFloat`), toute différence ailleurs est une
  erreur.
- Programme de test x86-64 **`shaders`** (statique et PIE) : motif entier, textures avec répétition, DISCARD,
  ensemble de Mandelbrot en virgule fixe (REP), programme flottant, animation de 48 images présentées, refus ;
  sortie recalculée indépendamment par `scripts/x86-test-outputs.py shaders` (interprète Python de la partie
  entière). Tests unitaires `ShaderTest.cpp` ; aides de test communes `GpuTestSupport.h`. 225 tests au total
  (dont une mesure de débit sautée sauf `PS5V_SHADER_BENCH=1`) ; `shaders` exécuté 90 fois (1, 2, 4 cœurs ;
  référence, Vulkan, compare) : sortie toujours identique.

### Mesuré (Vulkan = llvmpipe, Xeon 2,3 GHz, 4 threads)
- Chaque instruction seule sur tous les pixels, opérandes ordinaires : **identique bit à bit** (57 programmes) ;
  sur des motifs de 32 bits quelconques, les seules différences viennent des dénormaux.
- 1 000 programmes entiers aléatoires et 1 000 programmes flottants sans division, racine ni couleur
  interpolée : **identiques** (6,1 M pixels chacun) ; 1 001 modules validés par `spirv-val`.
- Flottants avec division, racine et couleur interpolée : 2 553 pixels sur 6,1 M différents (0,04 %), écart max
  182 ; causes établies : llvmpipe ramène les dénormaux à 0 (plus aucune différence quand on les ramène à 0
  des deux côtés) et interpole à 375 ulp près, écart qu'une comparaison ou une lecture de texture peut amplifier.
- Débit : 286 instructions par pixel, 118 M pixels/s (Vulkan) contre 1,6 M pixels/s (référence, 448 M
  instructions/s) ; traduction d'un programme : 0,06 ms en SPIR-V, 2,9 ms avec la création du pipeline.
- Contre-épreuves : SAR et FFLOOR volontairement mal traduits → détectés (FFLOOR seulement par le test
  « chaque instruction seule », ajouté pour cela) ; SAR faussé dans l'interprète Python → détecté.

### Non vérifié
- GPU réels (NVIDIA, AMD, Intel), exécution sous Windows du moteur Vulkan (compilé avec MinGW uniquement).

## [0.8.0] — 2026-11-27 — processeur de commandes graphiques expérimental

### Ajouté
- **Commandes graphiques** (`src/gpu`) : format PVG **inventé pour le projet** (ce n'est pas le GPU de la
  PS5) — créer une surface RGBA8, effacer, copier, téléverser depuis la mémoire invitée, relire vers elle,
  dessiner des triangles (sommets en virgule fixe 28.4, couleur en aplat ou interpolée). Chaque paquet est
  validé ; le premier paquet hors format arrête la soumission avec un message explicite (code, octet, raison).
- **Appel 16 `gpu_submit(adresse, octets)`** (ABI de test v3) : synchrone, soumissions de plusieurs threads
  sérialisées, accès mémoire avec les droits de l'invité. En-tête `tests/x86/src/ps5v_gpu.h`.
- **Rendu logiciel de référence** exact en entiers : centres de pixels, règle haut-gauche, interpolation
  arrondie au plus proche.
- **Moteur Vulkan sans fenêtre** : images RGBA8, passe de rendu, pipelines aplat et interpolé, copies et
  transferts ; zone d'affichage (-2048, -2048, 4096, 4096) pour des positions exactes au 1/16 de pixel ; GPU
  matériel préféré (`PS5V_GPU_DEVICE` pour en choisir un).
- **Comparaison pixel à pixel** : `ps5v-cli x86run --gpu reference|vulkan|compare`, `--gpu-dump DIR` (PNG,
  et images des écarts) ; liste « GPU » et surfaces affichées dans la page Analyse x86-64.
- Programme de test **`gpu`** (statique et PIE) ; sortie recalculée indépendamment par
  `scripts/x86-test-outputs.py gpu` (rastériseur Python écrit à partir du format). 211 tests au total.

### Mesuré (Vulkan = llvmpipe, Xeon 2,3 GHz, 4 threads)
- Aplats : 400 scènes aléatoires, **52 765 200 pixels identiques** entre Vulkan et la référence ; programme
  `gpu` : 1 062 656 pixels comparés, 0 différent.
- Couleurs interpolées : 3 554 pixels sur 52,8 M diffèrent, d'un pas au plus.
- Contre-épreuve : règle de remplissage inversée dans la référence → la comparaison échoue.
- Débit : grands triangles 184 M pixels/s (référence) contre 11,7 G pixels/s (Vulkan) ; petits triangles
  4,1 contre 2,1 M triangles/s.

### Corrigé
- Compilation croisée MinGW : les en-têtes Vulkan téléchargés sont marqués comme en-têtes système (leurs
  macros produisaient des avertissements, aussi dans `VulkanProbe.cpp`, masqués jusqu'ici par des compilations
  incrémentales).

### Non vérifié
- GPU réels (NVIDIA, AMD, Intel) et exécution sous Windows du moteur Vulkan (compilé avec MinGW uniquement).

## [0.7.0] — 2026-11-27 — code traduit élargi : vectoriel, division, retours

### Ajouté
- **Code traduit vectoriel** (VEX : AVX, AVX2, FMA) : registres `ymm` invités dans les `ymm` hôtes pendant
  le code traduit, MXCSR par défaut (comme l'interpréteur), `xmm6`–`xmm15` hôtes sauvegardés sous Windows,
  alignement vérifié pour `vmovaps`/`vmovapd`/`vmovdqa` ; seulement si l'hôte a AVX, AVX2, FMA (CPUID,
  XGETBV). **BMI1, BMI2, `popcnt`, `lzcnt`** traduits si l'hôte a l'extension.
- **Division traduite** (`div`, `idiv` 16/32/64 bits) : diviseur nul, quotient trop grand, dividende non
  étendu et diviseur −1 laissés à l'interpréteur (`#DE` précis) ; drapeaux conservés comme dans
  l'interpréteur.
- **Table de cibles indirectes** dans le code traduit : `ret`, `jmp`/`call` par registre ou mémoire sautent
  directement au bloc traduit de la cible quand il existe (`calls` : 2,3 M sorties vers l'interpréteur →
  1 155).
- **Programmes de test `vector` et `calls`** (statiques et PIE, 11 à 19 M instructions), sorties attendues
  calculées indépendamment par `scripts/x86-test-outputs.py` ; 8 instructions ajoutées à l'interpréteur pour
  `vector.c` (`vpmuludq`, `vpermq`, `vpblendd`, `vpcmpgtq`, `vblendvps`, `vcvtdq2pd`, `vpackssdw`, `vpextrd` ;
  230 mnémoniques), 26 cas différentiels.
- `ps5v-cli x86run --jit-threshold N`. Tests : divisions traduites y compris toutes les fautes, registres
  8 bits, nouveaux programmes dans toutes les comparaisons. 200 tests au total.

### Corrigé
- Code traduit : les registres `r8b`–`r15b`, `spl`, `bpl`, `sil`, `dil` n'étaient pas reconnus comme utilisés
  (`ZydisRegisterGetId` ne donne pas le numéro matériel des registres 8 bits) et pouvaient servir de registres
  de travail : octet faux écrit en mémoire (trouvé par `vector-pie`, isolé par comparaison pas à pas ; présent
  depuis la v0.6). Test de non-régression vérifié par contre-épreuve.
- `X86SystemTest.ThreadsAreSpreadOverTheCores` dépendait de l'ordonnanceur hôte sous charge : vérifié
  désormais en mode synchronisé, où la répartition est garantie.

### Mesuré (Release, Xeon 2,3 GHz, 4 threads, médianes de 5)
- `benchmark` 0,490 s (interpréteur) → 0,0318 s (v0.6) → **0,0169 s** ; natif 0,0074 s.
- `calls` 0,243 s → 0,243 s (v0.6, aucun gain) → **0,0574 s** ; natif 0,0081 s.
- `vector` 0,211 s → **0,0100 s** ; natif 0,0015 s.
- Instructions hôte par instruction invitée : `benchmark` 3,1, `calls` 8,6, `vector` 9,8.
- Cache de code partagé entre les cœurs : mesuré (traduction dupliquée ≤ 1 ms de temps processeur par
  exécution, rien sur les programmes à un thread), **non retenu**.

### Non vérifié
- Exécution sous Windows (compilation croisée MinGW uniquement), dont la sauvegarde des `xmm6`–`xmm15` et le
  mappage double.

## [0.6.0] — 2026-11-26 — performances de l'exécution x86-64, mesurées d'abord

### Ajouté
- **Recompilation dynamique des blocs** (`src/x86/X86Jit`, expérimentale, active par défaut sur un hôte
  x86-64) : instructions entières et atomiques ré-encodées pour l'hôte avec l'encodeur Zydis (registres
  invités dans les registres hôtes de même numéro, RSP invité dans le contexte), TLB logicielle par cœur dans
  le code traduit (défaut → l'interpréteur exécute l'instruction), blocs chaînés par sauts directs, budget
  d'instructions décompté à chaque entrée de bloc (comptes exacts), drapeaux sauvegardés et restaurés selon
  leur vivacité, W^X par mappage double (`memfd` / section partagée) avec repli sur `mprotect`.
  Vectoriel, division, chaînes et appels système restent interprétés.
- **Cœurs libres** (nouveau mode parallèle par défaut) : synchronisation traitée immédiatement par le cœur
  appelant sous un verrou noyau ; arrêt de tous les cœurs seulement pour `map`, `unmap`, `protect` et la
  création de thread ; `futex_wake`, `futex_wait` sans attente et `yield` sans concurrent servis sans sortir
  de l'interpréteur. Le mode v0.5 reste disponible (`--lockstep`).
- `ps5v-cli x86run --no-jit` (interpréteur seul), `--jit-verify` (deux exécutions déterministes comparées :
  sortie, fin, instructions par cœur et par thread, registres, empreinte de toute la mémoire invitée),
  `--lockstep`, `--profile` (où va le temps). Case *Recompilation dynamique* dans la page Analyse x86-64.
- `GuestMemory::generation()` (TLB vidées seulement si la carte mémoire a changé), `SystemConfig::hashMemory`,
  statistiques de traduction dans `SystemRunResult`.
- Tests : test différentiel exécuté aussi à travers le code traduit, égalité code traduit / interpréteur sur
  tous les programmes, les trois modes d'ordonnancement couverts explicitement. 198 tests au total.
- [docs/x86-performance.md](docs/x86-performance.md) : profils, changements, mesures, décision.

### Modifié
- Instructions atomiques `lock add/sub/and/or/xor/inc/dec`, `xadd`, `xchg` : une seule opération atomique
  matérielle au lieu d'une boucle de comparaison-échange.
- Encodeur Zydis activé dans la compilation (`ZYDIS_FEATURE_ENCODER`).

### Mesuré (Release, Xeon 2,3 GHz, 4 threads, médianes de 5)
- `benchmark` : 0,493 s → **0,032 s (×15)** avec le code traduit ; le natif reste 4,3 fois plus rapide.
- `parallel` : 0,388 s → **0,0084 s (×46)** sur 1 cœur ; au-delà de 2 cœurs, plus d'accélération (programme
  de 5 ms, coûts fixes). Interpréteur seul : ×3,9 sur 4 cœurs en cœurs libres (×3,5 en mode v0.5).
- `threads` (contention) : sur 4 cœurs, 0,0266 s en cœurs libres, 0,0224 s en mode v0.5 ; le même
  algorithme natif est lui aussi environ 5 fois plus lent sur 4 processeurs que sur 1.
- Instructions hôte par instruction invitée : 143,5 → 8,0 (`benchmark`), 131,3 → 1,5 (`parallel`).
- Essayé puis retiré : attente active sur le verrou noyau (plus lent sur 4 cœurs).
- Contre-épreuves : saut conditionnel inversé et décompte faussé détectés par `--jit-verify` ; drapeaux non
  restaurés détectés par le test différentiel seulement.

### Non vérifié
- Exécution sous Windows (compilation croisée MinGW uniquement), dont le mappage double et le code traduit.

## [0.5.0] — 2026-11-26 — couche système minimale et threads x86-64 multi-cœurs

### Ajouté
- **Couche système x86-64** (`src/x86/X86System`), ABI de test v2 (16 appels, inventée pour le projet) :
  `map` / `unmap` / `protect`, horloge monotone, base FS, création / fin / attente de threads, futex, `yield`.
  TLS ELF (`PT_TLS`) mis en place pour chaque thread (variante II).
- **Threads sur 1 à 8 cœurs invités** : un interpréteur par cœur, mémoire partagée, quanta exécutés par
  `emu::QuantumRunner`, le moteur SMP de la v0.2 extrait de la machine PVX-1 et partagé ; mode séquentiel
  déterministe ; tourniquet quand il y a plus de threads que de cœurs ; appels « noyau » traités entre deux
  quanta ; détection et explication des interblocages ; budget d'instructions exact en multi-cœur.
- **Instructions atomiques** : préfixe `lock` (add, adc, sub, sbb, and, or, xor, inc, dec, neg, not, xadd,
  cmpxchg) et `xchg` mémoire réellement atomiques (`std::atomic_ref`), `xadd`, `cmpxchg`, `mfence`, `lfence`,
  `sfence`. Segments FS/GS.
- Instructions exigées par du code compilé : `vpunpcklqdq`, `vpcmpeqd`, `vpcmpeqq` (222 mnémoniques au total).
- `GuestMemory::unmapRam`. Exécution native : appels mémoire et horloge de l'ABI v2 (threads et TLS refusés
  explicitement).
- `ps5v-cli x86run --cores N [--sequential] [--quantum N]` ; choix des cœurs dans la page Analyse x86-64.
- Programmes de test `heap`, `tls`, `threads`, `parallel`, `syscalls`, `deadlock`, `threadfault`, en-tête
  `ps5v_system.h` (mutex à futex). 194 tests au total.

### Mesuré
- `parallel` (8 threads, 56 M instructions) : ×2,1 sur 2 cœurs, ×2,9 sur 3 et 4 cœurs (hôte à 4 threads).
- `threads` (dominé par la synchronisation) : ≈ 2,6 fois plus lent sur 4 cœurs que sur 1.
- Test différentiel en campagne longue : 7 420 000 exécutions (371 formes), aucune divergence.
- Contre-épreuve : avec des `lock` volontairement non atomiques, l'échec est détecté à chaque essai.

### Non vérifié
- Exécution sous Windows (compilation croisée MinGW uniquement), dont le chemin natif.

## [0.4.0] — 2026-11-25 — interpréteur x86-64 et exécution native comparée

### Ajouté
- **Interpréteur x86-64** (`src/x86/X86Interpreter`) construit sur le décodeur Zydis : 214 mnémoniques
  (entiers du code C compilé, BMI1/BMI2, AVX/AVX2/FMA en VEX), drapeaux exacts, registres `ymm`, blocs de
  base mis en cache (pages non inscriptibles uniquement) et chaînés, fautes précises (`#DE`, `#UD`, `#GP`
  d'alignement, fautes mémoire). Toute instruction hors du sous-ensemble arrête le programme avec un
  message explicite (adresse, octets, instruction, raison).
- **Appels système interceptés** : `syscall` transmis à l'ABI de test du projet (exit, putchar, puts).
- **Exécution native comparée** (`src/x86/NativeRunner`) : `syscall` remplacé par `ud2`, piège traité par
  l'hôte (SIGILL sur pile de signal alternative sous Linux, gestionnaire vectorisé sous Windows), pile
  dédiée, délai maximal. Sans isolation : réservée aux programmes de test.
- `ps5v-cli x86run <elf> [--max N] [--trace N] [--native] [--compare] [--timeout S]` ; boutons *Exécuter* et
  *Comparer avec l'exécution native* dans la page Analyse x86-64 ; option `--analyze-run`.
- Programmes de test `benchmark` (crible, hachage, produit scalaire), `fault`, `spin`.
- **Test différentiel** : 333 formes d'instructions exécutées par l'interpréteur et par le processeur hôte
  avec des entrées aléatoires (`scripts/gen-x86-diff-cases.py`, encodages `llvm-mc`). 179 tests au total.

### Mesuré
- Les 8 programmes de test (et `benchmark`) : sorties exactes dans l'interpréteur, identiques à l'exécution
  native. Campagne différentielle longue : 6 660 000 exécutions, aucune divergence.
- `benchmark` (59,9 M instructions) : interpréteur 116 à 135 MIPS, **53 à 76 fois plus lent** que
  l'exécution native (Release, Xeon 2,1 GHz).

### Corrigé (trouvé par les nouveaux tests)
- Décalage ou rotation 32 bits de compte nul : les 32 bits hauts du registre sont mis à zéro, comme sur le
  processeur réel.
- Exécution native en Release : retour du gestionnaire de piège refusé par la glibc renforcée.

### Non vérifié
- Exécution native sous Windows (compilée par MinGW uniquement) ; propagation des NaN à deux opérandes NaN.

## [0.3.0] — 2026-11-25 — chargeur ELF64 et décodeur x86-64 (analyse statique)

### Ajouté
- **Programmes x86-64 de test** (`tests/x86`) : 4 programmes C autonomes (`hello`, `fibonacci`,
  `relocations`, `simd` AVX2/FMA) compilés avec Clang/LLD 18 en versions statique et PIE, avec une ABI de
  test propre au projet ; génération reproductible à l'octet près (`scripts/build-x86-tests.sh`) et
  listings `llvm-objdump` de référence versionnés.
- **Chargeur ELF64** (`src/loader`) : ELF64 x86-64 `ET_EXEC` et PIE sans chargeur dynamique, segments,
  BSS, droits par page, relocations `R_X86_64_RELATIVE`, RELRO en lecture seule, PIE chargé au-dessus de
  4 Gio. Refus explicite de tout fichier chiffré, signé ou non pris en charge (32 bits, autre architecture,
  liaison dynamique, autres relocations…) ; lecture bornée des fichiers non fiables.
- **Désassembleur x86-64** (`src/x86`) avec **Zydis 4.1.1** (MIT) : syntaxe Intel alignée sur
  `llvm-objdump`, cibles de branchement à l'adresse invitée, octets invalides signalés.
- **Mémoire invitée 64 bits** : espace de 47 bits, table radix à quatre niveaux au-delà de 4 Gio
  (chemin rapide inchangé en dessous).
- `ps5v-cli elf <fichier> [--load] [--base ADR]`, `ps5v-cli x86dis <fichier> [--base ADR] [--max N]` ;
  `ps5v-cli probe` valide désormais les ELF avec le chargeur.
- Page **Analyse x86-64** dans l'interface (résumé, carte mémoire effective, listing) et option
  `PS5Virtual --analyze <fichier>` ; programmes de test copiés dans `<exe>/x86-tests`.
- Inventaire des fonctionnalités : zone « x86-64 (analyse) » ; la zone « PS5 » reste entièrement « absent ».
- 161 tests (20 nouveaux), dont la comparaison des 1 870 instructions des programmes de test avec
  `llvm-objdump` : adresses et longueurs identiques ; 1 451 textes identiques tels quels, 419 après
  normalisation de 5 conventions d'écriture documentées (`docs/elf-x86.md`).

### Mesuré
- Interpréteur PVX-1 après l'extension 64 bits : 126 à 131 MIPS par cœur (≈127 en 0.2.0).

### Non fait
- Aucune instruction x86-64 n'est exécutée (étape 0.4) ; aucun exécutable PS5 n'est pris en charge.

## [0.2.0] — 2026-11-25 — exploitation du matériel du PC

### Ajouté
- **Machine invitée multi-cœurs** : 1 à 8 cœurs PVX-1, contrôleur SMP (démarrage des cœurs secondaires,
  réveil), registre `CR_CORE_ID`, instructions `AMOADD`, `AMOSWAP`, `CAS`, `FENCE`, `PAUSE`, exécution
  par quanta synchronisés ; mode parallèle (un thread hôte par cœur) et mode séquentiel déterministe.
- **Barrière de synchronisation « attente active puis blocage »** : accélération mesurée ×2,5 sur 3 cœurs
  (×1,5 avec la barrière standard).
- **Module `host`** : topologie du processeur (cœurs physiques, logiques, performants / économes),
  réglage des threads (nom, priorité, sortie du mode économie d'énergie, cœur préféré / affinité),
  allocation de la RAM invitée par le système (pages larges, verrouillage, libération des pages inutilisées).
- **Profil matériel automatique** mesuré au premier lancement et sur demande ; page **Matériel** (cœurs
  invités en direct, réglages appliqués, GPU) ; section *Matériel de ce PC* dans la configuration.
- **GPU** : choix par nom ou automatique (dédié, puis mémoire dédiée) ; demande du GPU haute performance
  sur les portables NVIDIA Optimus / AMD PowerXpress.
- `ps5v-cli run --cores N [--sequential]`, `ps5v-cli bench --cores N [--quantum N]`, topologie et profil
  recommandé dans `ps5v-cli sysinfo`.
- Programmes `smp_parallel_sum` et `smp_render_demo` ; chaque programme homebrew est testé sur 1 et 4 cœurs.
- 141 tests (35 nouveaux).

### Corrigé
- La remise à zéro de la RAM invitée touchait toutes les pages (mémoire résidente inutile) : les pages
  sont désormais rendues au système.

### Non vérifié
- Exécution des réglages Windows (compilés par compilation croisée uniquement), PC à plusieurs GPU.

## [0.1.0] — 2026-11-25

### Ajouté
- **Cœur** : journalisation thread-safe (console, fichier, tampon mémoire), configuration INI validée
  (valeurs corrigées et signalées), type `Result<T>`.
- **Machine expérimentale** : mémoire invitée 32 bits paginée (R/W/X, MMIO, page 0 piégée), processeur
  pédagogique PVX-1 (59 instructions, exceptions vectorisées, double faute, trace), assembleur deux passes
  et désassembleur, contrôleur d'interruptions 16 lignes, ordonnanceur à événements par cycles avec saut
  d'inactivité (WFI), périphériques (console, minuteur, vidéo 320×180 + VSync, manette, infos système),
  appels système de test, format binaire `.pvx`.
- **Exécution** : thread d'émulation cadencé sur une fréquence cible, pause / pas à pas / arrêt, mesures
  réelles (cycles/s, instructions/s, charge), rapport de faute détaillé.
- **Diagnostic hôte** : CPU et mémoire du processus (Windows/Linux), informations système, extensions x86
  via CPUID, sonde Vulkan à l'exécution.
- **Interface Qt 6** : tableau de bord, bibliothèque, affichage, diagnostic (registres, désassemblage,
  trace, mémoire, périphériques, ordonnanceur), performances (graphiques), journal filtrable, manettes,
  fonctionnalités, à propos, fenêtre de configuration ; thème sombre original.
- **Rendu** : vue Vulkan (`QVulkanWindow`, texture du framebuffer, scène de test, temps GPU par requêtes
  timestamp, gestion UNORM/sRGB, GPU dédié privilégié, repli logiciel automatique) et vue logicielle.
- **Entrées** : manettes SDL3 (détection à chaud, vibration, LED, zone morte), clavier comme manette.
- **Outils** : `ps5v-cli` (`run`, `asm`, `disasm`, `probe`, `bench`, `sysinfo`, `features`).
- **Tests** : 106 tests CTest — unitaires, intégration, 7 programmes homebrew avec résultats attendus,
  tests de bout en bout du CLI ; test empêchant de déclarer une fonctionnalité PS5 comme implémentée.
- **Windows** : presets CMake (VS 2022, Ninja + MSVC), `windeployqt` automatique, scripts PowerShell
  (`check-env`, `build-windows`, `compile-shaders`), configuration VS Code, workflow CI Windows/Linux,
  chaîne de compilation croisée MinGW-w64.
- **Documentation** : architecture, feuille de route, limites, spécification PVX-1, informations publiques
  sur la PS5 (connu / hypothèses / inconnu), dépendances, licences.

### Non vérifié
- Compilation MSVC et exécution sous Windows (CI prête, non exécutée), GPU réels, manettes physiques.
