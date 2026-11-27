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
            "Aucun processeur de commandes ni recompilation de shaders. Le rendu Vulkan actuel n'affiche que "
            "le framebuffer de la machine expérimentale.",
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
