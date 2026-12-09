#include "compatibility/FeatureRegistry.h"

#include <array>

namespace ps5v::compat {

std::string_view toString(FeatureStatus status) {
    switch (status) {
        case FeatureStatus::Implemented: return "Implémenté";
        case FeatureStatus::Experimental: return "Expérimental";
        case FeatureStatus::Absent: return "Absent";
        case FeatureStatus::OutOfScope: return "Hors périmètre";
    }
    return "?";
}

namespace {
using S = FeatureStatus;
constexpr std::array kFeatures = {
    // --- Experimental machine (not PS5 hardware) ------------------------------------------
    Feature{"Machine expérimentale", "Mémoire virtuelle invitée", S::Implemented,
            "Espace 47 bits (table rapide sous 4 Gio), pages de 4 Kio, permissions R/W/X, page 0 piégée, périphériques MMIO, "
            "détection des fautes.",
            "tests unitaires GuestMemory*"},
    Feature{"Machine expérimentale", "CPU pédagogique PVX-1", S::Implemented,
            "Interpréteur d'un jeu d'instructions inventé pour le projet (64 instructions, 16 registres "
            "64 bits). Ce n'est PAS le processeur de la PS5.",
            "tests unitaires Cpu* + programmes homebrew"},
    Feature{"Machine expérimentale", "Multi-cœurs (SMP, 1 à 8 cœurs)", S::Implemented,
            "Cœurs invités démarrés par un contrôleur SMP, instructions atomiques (AMOADD, AMOSWAP, CAS, FENCE), "
            "exécution par quanta, chaque cœur sur son propre thread hôte.",
            "tests SmpTest* + tous les programmes homebrew sur 1 et 4 cœurs"},
    Feature{"Machine expérimentale", "Assembleur / désassembleur PVX-1", S::Implemented,
            "Assembleur deux passes (étiquettes, expressions, sections .text/.data, pseudo-instructions).",
            "tests unitaires Assembler*"},
    Feature{"Machine expérimentale", "Interruptions et exceptions", S::Implemented,
            "Contrôleur 16 lignes, table de vecteurs, exceptions (opcode invalide, faute mémoire, "
            "division par zéro, PC non aligné).",
            "tests unitaires + homebrew timer_irq / exception_handler"},
    Feature{"Machine expérimentale", "Ordonnanceur d'événements", S::Implemented,
            "Ordonnanceur à événements discrets cadencé par les cycles invités (minuteur, VSync), saut des "
            "périodes d'inactivité (WFI).",
            "tests unitaires Scheduler*"},
    Feature{"Machine expérimentale", "Périphériques de test", S::Implemented,
            "Console de débogage, minuteur, contrôleur vidéo 320×180, registres de manette, informations système.",
            "tests d'intégration Machine*"},
    Feature{"Machine expérimentale", "Format de programme .pvx", S::Implemented,
            "Lecture validée (bornes, chevauchements, permissions) et écriture.", "tests ProgramImage*"},
    Feature{"Exécution", "Exécution cadencée multi-thread", S::Implemented,
            "Thread d'émulation cadencé sur une fréquence invitée cible, pause, pas à pas, mesures réelles.",
            "tests ExecutionController*"},
    Feature{"Outils", "Journalisation", S::Implemented, "Console, fichier et tampon mémoire (console de logs).",
            "tests Logger*"},
    Feature{"Outils", "Configuration INI", S::Implemented, "Lecture/écriture, validation et correction des valeurs.",
            "tests Config*"},
    Feature{"Outils", "Mesures de l'hôte", S::Implemented,
            "Utilisation CPU et mémoire du processus, informations système, extensions x86 (CPUID).",
            "tests HostMetrics* (vérifications de cohérence)"},
    // --- Host integration ------------------------------------------------------------------
    Feature{"Matériel hôte", "Profil matériel automatique", S::Implemented,
            "Mesure de la vitesse de l'interpréteur, topologie du processeur, mémoire libre, GPU : réglages proposés "
            "et appliqués au premier lancement.",
            "tests HardwareProfile* ; vérifié sur la machine de développement"},
    Feature{"Matériel hôte", "Topologie CPU et réglage des threads", S::Experimental,
            "Cœurs physiques / logiques, cœurs performants et économes, priorité des threads, sortie du mode "
            "économie d'énergie, cœur préféré ou affinité stricte.",
            "tests CpuTopology*, ThreadTuning* sous Linux ; API Windows compilées (MinGW) mais non exécutées"},
    Feature{"Matériel hôte", "RAM invitée : pages larges, verrouillage", S::Experimental,
            "Allocation de la RAM invitée par le système (pages libérées tant qu'inutilisées), pages larges et "
            "verrouillage si autorisés, avec repli.",
            "tests HostMemory* sous Linux ; chemin Windows compilé, non exécuté"},
    Feature{"Matériel hôte", "Choix du GPU", S::Experimental,
            "GPU choisi par nom ou automatiquement (dédié en priorité, puis mémoire dédiée) ; GPU haute performance "
            "demandé aux pilotes NVIDIA Optimus / AMD PowerXpress.",
            "vérifié avec un seul périphérique Vulkan logiciel ; aucun PC à plusieurs GPU testé"},
    Feature{"Rendu", "Rendu Vulkan", S::Experimental,
            "Affichage du framebuffer invité et d'une scène de test via QVulkanWindow, mesure GPU par "
            "requêtes timestamp.",
            "vérifié sur Vulkan logiciel (llvmpipe) uniquement ; GPU réels non testés par le projet"},
    Feature{"Rendu", "Rendu logiciel de repli", S::Experimental, "Affichage via QPainter si Vulkan est indisponible.",
            "vérifié manuellement (captures d'écran)"},
    Feature{"Entrées", "Manettes SDL3 (Xbox, DualSense...)", S::Experimental,
            "Détection, boutons, axes, vibration et LED via SDL3, transmis aux registres de la machine.",
            "compilé et initialisé ; aucune manette physique testée par le projet"},
    Feature{"Entrées", "Clavier comme manette", S::Experimental, "Flèches, Z/X/A/S, Entrée, Retour arrière.",
            "vérifié manuellement (captures d'écran)"},
    // --- x86-64 (project test programs; NOT PS5 software) ------------------------------------------
    Feature{"x86-64", "Interpréteur x86-64 (sous-ensemble défini)", S::Implemented,
            "230 mnémoniques : instructions entières du code C compilé, BMI1/BMI2, AVX/AVX2/FMA (encodage VEX), "
            "atomiques, segments FS/GS, mode 64 bits utilisateur. Toute instruction hors du sous-ensemble (x87, "
            "SSE non VEX, AVX-512, instructions système, chaînes...) arrête le programme avec un message explicite.",
            "programmes de test : sorties exactes ; 397 formes d'instructions comparées au processeur hôte "
            "(entrées aléatoires) ; fautes précises testées"},
    Feature{"x86-64", "Couche système minimale (ABI de test v2)", S::Implemented,
            "16 appels : sortie console, mémoire dynamique (map / unmap / protect), horloge monotone, base FS, "
            "threads (création, fin, attente), futex, yield. TLS ELF (PT_TLS) mis en place pour chaque thread. "
            "Convention inventée pour le projet : ce n'est PAS l'interface système de la PS5.",
            "tests X86SystemTest* (programmes heap, tls, syscalls : chaque code d'erreur vérifié)"},
    Feature{"x86-64", "Threads x86-64 sur plusieurs cœurs", S::Implemented,
            "1 à 8 cœurs invités sur des threads hôtes : cœurs libres (v0.6, synchronisation traitée par le cœur "
            "appelant, arrêt de tous les cœurs seulement pour la carte mémoire), tours synchronisés de la v0.2 "
            "(--lockstep) ou séquentiel déterministe ; plus de threads que de cœurs : tourniquet ; instructions "
            "atomiques réellement atomiques (lock, xchg, cmpxchg, xadd) ; interblocage détecté et expliqué.",
            "programmes threads, tls, parallel sur 1 à 8 cœurs ; 300 exécutions parallèles sans écart ; "
            "contre-épreuve (atomicité volontairement cassée détectée)"},
    Feature{"x86-64", "Recompilation dynamique des blocs (v0.6, v0.7)", S::Experimental,
            "Blocs fréquents ré-encodés en code hôte (registres invités dans les registres hôtes, ymm compris, TLB "
            "logicielle par cœur, blocs chaînés, table de cibles indirectes pour ret / jmp / call indirects, budget "
            "d'instructions exact, W^X par mappage double). Entiers, atomiques, BMI, vectoriel VEX (AVX/AVX2/FMA) et "
            "divisions (fautes #DE laissées à l'interpréteur) ; chaînes, appels système et registres AH..DH restent "
            "interprétés. Active par défaut sur un hôte x86-64 ; ×29 sur benchmark, ×21 sur vector, ×4,2 sur calls, "
            "mesuré.",
            "identique à l'interpréteur sur 16 programmes × 2 × 2 configurations (sortie, instructions, registres, "
            "mémoire) ; 385 formes comparées au processeur hôte ; contre-épreuves détectées ; Linux seulement"},
    Feature{"Rendu", "Processeur de commandes graphiques (v0.8)", S::Experimental,
            "Les programmes de test x86-64 écrivent des commandes (créer une surface, effacer, copier, téléverser, "
            "relire, dessiner des triangles en aplat ou interpolés) dans un tampon et le soumettent (appel 16). Format "
            "PVG inventé pour le projet, refus explicite de tout paquet hors format. Exécution par un rendu logiciel "
            "de référence exact (centres de pixels, règle haut-gauche) et par Vulkan sans fenêtre ; mode compare : "
            "images comparées pixel à pixel après chaque soumission ; export PNG. Ce n'est pas le GPU de la PS5.",
            "llvmpipe : 52,8 M pixels de 400 scènes aléatoires identiques en aplat, écart max 1 en interpolé ; "
            "programme gpu recalculé indépendamment en Python ; GPU réels non testés"},
    Feature{"Rendu", "Shaders de pixels programmables (v0.9)", S::Experimental,
            "Jeu d'instructions PVS inventé pour le projet (32 registres, entiers et flottants, textures RGBA8 lues "
            "au plus proche avec répétition, DISCARD, REP déroulé) ; programmes chargés et utilisés par les paquets "
            "LOAD_PROGRAM / DRAW_PROGRAM, validés avec refus explicite. Interprétés sur le processeur (référence) et "
            "traduits directement en SPIR-V pour Vulkan. PRESENT affiche une surface dans la fenêtre (vue Écran de "
            "la page Analyse x86-64) ou l'enregistre (--gpu-frames). Ce ne sont pas les shaders de la PS5.",
            "llvmpipe : chaque instruction identique bit à bit ; 1 000 programmes entiers aléatoires et 1 000 "
            "flottants sans division / racine / interpolation identiques (6,1 M pixels chacun) ; avec : écart mesuré "
            "(dénormaux ramenés à 0 par llvmpipe, interpolation) ; spirv-val sur 1 001 modules ; programme shaders "
            "recalculé en Python ; GPU réels non testés"},
    Feature{"Rendu", "Branches et boucles des shaders PVS (v0.10)", S::Experimental,
            "IF / ELSE / ENDIF, LOOP n / BREAK / ENDLOOP imbriqués jusqu'à 8 niveaux, pire cas borné (2^20 instructions "
            "par pixel) vérifié au chargement ; traduits en flot de contrôle structuré SPIR-V (OpSelectionMerge, "
            "OpLoopMerge).",
            "programmes aléatoires avec branches et boucles identiques à Vulkan (entiers, flottants exacts) ; spirv-val ; "
            "erreur de dominance trouvée par les tests et corrigée ; programme rdna recalculé en Python"},
    Feature{"Rendu", "Sous-ensemble de l'ISA RDNA 2 publiée par AMD (gfx1030) (v0.10)", S::Experimental,
            "257 instructions (scalaires, vectorielles, comparaisons, branchements, image_load) décodées, interprétées par "
            "vagues de 32 voies (EXEC, VCC, SCC, FLOAT_MODE) et traduites en SPIR-V (une voie par invocation, blocs "
            "répartis par OpSwitch, FMA exacte en doubles, conversion UNORM exacte). Shaders écrits pour le projet en "
            "LLVM IR et compilés par le backend AMDGPU libre de LLVM ; paquet LOAD_RDNA. Ce ne sont pas des shaders PS5 ; "
            "sémantique non vérifiée sur un vrai GPU RDNA 2.",
            "décodage identique à llvm-objdump (3 387 + 249 instructions) ; 7 shaders identiques au modèle de leur source "
            "et à Vulkan ; programmes aléatoires du sous-ensemble identiques à Vulkan ; programme rdna recalculé en Python"},
    Feature{"Rendu", "Shaders de calcul RDNA 2 (v0.11)", S::Experimental,
            "Groupes de vagues de 32 voies : tampons bruts (surfaces), s_buffer_load, LDS, barrières, atomiques, DPP16, "
            "v_readlane / v_writelane / v_permlane(x)16 / v_mbcnt, ds_bpermute / ds_swizzle ; paquets LOAD_RDNA_CS et "
            "DISPATCH_RDNA ; traduits en shaders de calcul Vulkan (modèle « voie » à phases, ou « vague » avec votes en "
            "mémoire partagée). Opérations entre voies : groupe d'une seule vague. Shaders écrits pour le projet, pas PS5.",
            "décodage identique à llvm-objdump (4 586 + 462 instructions) ; 6 shaders identiques au modèle de leur source et "
            "à Vulkan ; programmes aléatoires en vagues de calcul identiques à Vulkan ; programme compute recalculé en Python"},
    Feature{"Rendu", "Pipeline graphique RDNA 2 (v0.12)", S::Experimental,
            "Shaders de sommets qui lisent leurs sommets dans des tampons et exportent position et paramètres (exp pos0 / "
            "param), shaders de pixels qui interpolent (v_interp_p1 / p2 / mov_f32) et exportent leur couleur (exp mrt0) ; "
            "paquets LOAD_RDNA_VS, LOAD_RDNA_PS et DRAW_RDNA ; rastérisation à 8 bits de sous-pixel, barycentriques à "
            "correction de perspective ; traduits en shaders de sommets et de pixels Vulkan. Interpolation choisie par le "
            "projet. Shaders écrits pour le projet, pas PS5.",
            "décodage identique à llvm-objdump (4 778 + 584 instructions) ; 6 shaders identiques au modèle de leur source ; "
            "couverture identique à Vulkan, couleurs identiques à w = 1 et ±1 en perspective ; écart d'interpolation mesuré "
            "(1,46 ulp en moyenne à w = 1) ; programme graphics recalculé en Python"},
    Feature{"Rendu", "Scènes 3D RDNA 2 (v0.13)", S::Experimental,
            "Paquet DRAW_RDNA_3D : découpage des triangles contre les plans proche et lointain (Sutherland-Hodgman, "
            "point d'une arête calculé depuis son sommet intérieur, éventail), indices 16 / 32 bits, surface de "
            "profondeur float32 (test, écriture, 8 comparaisons VkCompareOp), mélange par l'alpha exporté sur les octets. "
            "Vulkan : indices lus par le shader de sommets, image de profondeur D32_SFLOAT, statistiques de découpage. "
            "Profondeur interpolée sur les positions accrochées (choix du projet) ; x et y découpés depuis la v0.14.",
            "référence identique à un modèle C++ et au calcul Python du programme scene3d (couleur, profondeur, 304 "
            "triangles dont 76 découpés en 118) ; Vulkan (llvmpipe) : couleurs à ±1, écart de profondeur mesuré (547 ulp en "
            "moyenne, 1,57 contre les positions non accrochées), découpage identique triangle par triangle dans le cône de "
            "vue ; contre-épreuves détectées"},
    Feature{"Rendu", "Faces, bande de garde et cibles multiples RDNA 2 (v0.14)", S::Experimental,
            "Rejet contre les six plans du volume de vue et découpage en x et y : bande de garde (±2w) sans profondeur et "
            "avec une seule cible, plans de la vue sinon (règle de llvmpipe, pas celle du matériel). Élimination des faces "
            "avant / arrière (sens horaire ou antihoraire) après découpage. Paquet DRAW_RDNA_MRT : 8 cibles de couleur "
            "(mrt0 à mrt7) ; profondeur écrite par le shader (mrtz : test après le shader, NaN -> 0, bornée à [0, 1]). "
            "Vulkan : passes de rendu à plusieurs cibles, cullMode / frontFace, FragDepth. Rendu de référence sur un thread "
            "(par tuiles sur plusieurs threads depuis la v0.15).",
            "référence identique à un modèle C++ et au calcul Python du programme gbuffer (toutes les cibles et la "
            "profondeur, 720 triangles dont 298 éliminés) ; primitives en sortie du découpage égales à celles de Vulkan "
            "(llvmpipe) partout : 466 dessins sur 466, 495 sur 495 avec élimination ; couleurs à ±2 ; débit mesuré (3,6 à "
            "7,4 M pixels/s à 1280 x 720) ; 8 contre-épreuves détectées"},
    Feature{"Rendu", "Rendu de référence par tuiles et échantillonnage des textures RDNA 2 (v0.15)", S::Experimental,
            "Rendu de référence parallèle : sommets, découpage et faces sur un thread, puis tuiles d'écran dessinées par "
            "plusieurs threads hôtes, chaque tuile dans l'ordre du dessin, vagues regroupant plusieurs sous-triangles tant "
            "qu'aucun pixel ne revient : images identiques au bit près quel que soit le nombre de threads. image_sample, "
            "image_sample_l, image_sample_lz (adresses NSA) et s_wqm_b32 : filtre au plus proche ou bilinéaire, répétition, "
            "bord ou miroir en u et en v (bits 12..8 du mot de texture), un seul niveau (plusieurs depuis la v0.16). Vulkan : "
            "un VkSampler par état. "
            "Descripteur et échantillonneur jamais écrits par le programme (refus au chargement).",
            "100 images des tuiles identiques à la référence d'un thread (1 à 8 threads, tuiles de 8 à 1024) ; débit 4 "
            "threads / 1 thread mesuré en 1280 x 720 (x3,38 à x3,98 sur 4 threads matériels), aucune accélération en "
            "64 x 48 (une seule tuile) ; échantillonnage identique à un modèle C++ (198 images) et au calcul Python du "
            "programme sampling ; Vulkan (llvmpipe) : au plus proche identique sauf en miroir sur les bords exacts des "
            "texels (llvmpipe réfléchit la coordonnée), bilinéaire à ±1 ; 21 contre-épreuves détectées"},
    Feature{"Rendu", "Quads 2 x 2, mipmaps et interprète pré-décodé RDNA 2 (v0.16)", S::Experimental,
            "Interprète pré-décodé : instructions vectorielles fréquentes décodées au chargement et exécutées pour 32 voies "
            "d'un coup, images identiques au chemin générique. Rendu de référence par quads 2 x 2 (fonctions d'arête par pas "
            "entiers), voies auxiliaires actives après s_wqm_b32, exports ignorés. Textures à plusieurs niveaux (jusqu'à 16, "
            "empilés dans une surface), niveau de détail implicite d'image_sample calculé sur chaque quad, niveau le plus "
            "proche ou linéaire entre niveaux, image_sample_b (biais). Vulkan : VkImage à plusieurs niveaux, mipmapMode, "
            "maxLod, opérande Bias.",
            "36 dessins pré-décodés identiques au bit près au chemin générique ; gain x1,19 à x1,44 en 64 x 48 et x1,23 à "
            "x1,72 en 1280 x 720 sur un thread ; quads : x1,14 à x1,41 du temps en 64 x 48, x0,83 à x1,04 en 1280 x 720 ; "
            "mipmaps identiques à un modèle C++ (72 images) et au calcul Python du programme mipmaps ; Vulkan (llvmpipe) : "
            "même niveau sauf aux seuils exacts k + 0,5, position entre niveaux à 0,047 de lambda au plus, couleurs à 12 au "
            "plus hors des seuils et du miroir des petits niveaux ; 25 contre-épreuves détectées"},
    Feature{"Rendu", "Rastérisation plus rapide, échanges dans les quads et image_sample_d RDNA 2 (v0.17)", S::Experimental,
            "Rendu de référence : quads bornés par les fonctions d'arête, vagues des seuls pixels ombrés pour les shaders qui "
            "ne voient pas leurs quads, première passe sur plusieurs threads, images inchangées au bit près. Shaders de "
            "pixels : DPP quad_perm et ds_swizzle_b32 en mode quad (dérivées fines et grossières de LLVM), mode quad entier "
            "après s_wqm_b32 ou mode exact ; échanges qui traversent les quads et branchements avec un échange refusés. "
            "image_sample_d (dérivées données). Vulkan 1.1 : OpGroupNonUniformQuadBroadcast, Grad ; dessin refusé sans "
            "opérations de quad en fragment. image_sample_c non pris en charge.",
            "144 images du banc identiques à la v0.16 ; gain x1,23 à x1,93 en 64 x 48 et x1,27 à x1,76 en 1280 x 720 "
            "sur un thread ; dérivées et mode exact identiques à un modèle C++ et "
            "au calcul Python du programme derivatives ; Vulkan (llvmpipe) : dérivées fines et mode exact identiques au bit "
            "près, dérivées de valeurs interpolées à l'écart de l'interpolation (jusqu'à 0,013 sur les petits triangles), "
            "image_sample_d à 2 près ; 11 refus testés ; 21 contre-épreuves détectées, une équivalente"},
    Feature{"x86-64", "Exécution native comparée", S::Experimental,
            "Les programmes de test s'exécutent aussi directement sur le processeur hôte (syscall remplacé par un "
            "piège) pour servir de référence et mesurer l'écart de vitesse ; appels mémoire et horloge de l'ABI v2 "
            "compris, threads et TLS refusés explicitement. Sans isolation : réservé aux programmes du projet.",
            "exécuté sous Linux (tests X86ProgramTest*) ; chemin Windows (VEH) compilé, non exécuté"},
    Feature{"x86-64", "Chargeur ELF64 x86-64 non chiffré", S::Implemented,
            "Exécutables ET_EXEC et PIE (ET_DYN) sans chargeur dynamique : segments PT_LOAD, BSS, permissions, "
            "relocations R_X86_64_RELATIVE, RELRO, PIE chargé au-dessus de 4 Gio. Tout le reste est refusé avec un "
            "message explicite ; un fichier chiffré ou signé n'est jamais déchiffré.",
            "tests ElfLoaderTest* (8 programmes de test, fichiers tronqués/corrompus)"},
    Feature{"x86-64", "Désassembleur x86-64 (Zydis)", S::Implemented,
            "Décodage et désassemblage en syntaxe Intel (AVX/AVX2/BMI inclus), cibles de branchement à l'adresse "
            "invitée, octets invalides signalés. Page « Analyse x86-64 » et ps5v-cli x86dis.",
            "X86DisassemblerTest : 2 467 instructions identiques à llvm-objdump 18 (après normalisation documentée)"},
    Feature{"x86-64", "Programmes de test x86-64 du projet", S::Implemented,
            "Programmes C autonomes compilés avec Clang/LLD (statiques et PIE), avec une ABI de test propre au "
            "projet (ce n'est pas l'ABI de la PS5).",
            "binaires versionnés + scripts/build-x86-tests.sh + listings llvm-objdump de référence"},
    // --- Real PS5 emulation -------------------------------------------------------------------
    Feature{"PS5", "Processeur x86-64 (AMD Zen 2)", S::Absent,
            "Un interpréteur exécute un sous-ensemble x86-64 sur les programmes de test du projet (zone x86-64), "
            "mais aucun logiciel PS5 : ni instructions système, ni environnement PS5.",
            "-"},
    Feature{"PS5", "Chargeur d'exécutables PS5", S::Absent,
            "Le chargeur ELF64 générique ne prend en charge aucun exécutable PS5 (modules, liaison dynamique, ABI) ; "
            "les fichiers chiffrés ou signés sont refusés.",
            "tests FileProbe*, ElfLoaderTest.RefusesEncryptedOrNonElfFiles"},
    Feature{"PS5", "Noyau / système d'exploitation invité", S::Absent, "Aucun appel système PS5 émulé.", "-"},
    Feature{"PS5", "GPU AMD RDNA 2", S::Absent,
            "Aucun élément du GPU de la PS5 (format de commandes, registres, variante de l'ISA). Le processeur de "
            "commandes et les shaders PVS (v0.8 à v0.10) sont inventés pour le projet ; le sous-ensemble RDNA 2 (v0.10, v0.11) "
            "suit l'ISA publique d'AMD (gfx1030) sur des shaders écrits pour le projet, pas sur des shaders PS5.",
            "-"},
    Feature{"PS5", "Audio, stockage SSD, réseau", S::Absent, "Non commencés.", "-"},
    Feature{"PS5", "Jeux commerciaux PS5", S::Absent,
            "Aucun jeu PS5 ne peut être lancé. Aucune compatibilité n'est revendiquée.", "-"},
    // --- Deliberate limits -------------------------------------------------------------------------
    Feature{"Limites", "Déchiffrement / contournement DRM", S::OutOfScope,
            "Le projet ne déchiffre aucun exécutable et n'utilise aucune clé propriétaire.", "-"},
    Feature{"Limites", "PSN, firmware propriétaire", S::OutOfScope,
            "Aucune connexion aux services Sony, aucun identifiant stocké, aucun firmware embarqué.", "-"},
};
}  // namespace

std::span<const Feature> features() { return kFeatures; }

}  // namespace ps5v::compat
