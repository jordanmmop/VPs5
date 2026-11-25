#include "compatibility/FeatureRegistry.h"

#include <array>

namespace ps5v::compat {

std::string_view toString(FeatureStatus status) {
    switch (status) {
        case FeatureStatus::Implemented: return "Implemente";
        case FeatureStatus::Experimental: return "Experimental";
        case FeatureStatus::Absent: return "Absent";
        case FeatureStatus::OutOfScope: return "Hors perimetre";
    }
    return "?";
}

namespace {
using S = FeatureStatus;
constexpr std::array kFeatures = {
    // --- Experimental machine (not PS5 hardware) ------------------------------------------
    Feature{"Machine experimentale", "Memoire virtuelle invitee", S::Implemented,
            "Espace 32 bits, pages de 4 Kio, permissions R/W/X, page 0 piegee, peripheriques MMIO, "
            "detection des fautes.",
            "tests unitaires GuestMemory*"},
    Feature{"Machine experimentale", "CPU pedagogique PVX-1", S::Implemented,
            "Interpreteur d'un jeu d'instructions invente pour le projet (59 instructions, 16 registres "
            "64 bits). Ce n'est PAS le processeur de la PS5.",
            "tests unitaires Cpu* + programmes homebrew"},
    Feature{"Machine experimentale", "Assembleur / desassembleur PVX-1", S::Implemented,
            "Assembleur deux passes (etiquettes, expressions, sections .text/.data, pseudo-instructions).",
            "tests unitaires Assembler*"},
    Feature{"Machine experimentale", "Interruptions et exceptions", S::Implemented,
            "Controleur 16 lignes, table de vecteurs, exceptions (opcode invalide, faute memoire, "
            "division par zero, PC non aligne).",
            "tests unitaires + homebrew timer_irq / exception_handler"},
    Feature{"Machine experimentale", "Ordonnanceur d'evenements", S::Implemented,
            "Ordonnanceur a evenements discrets cadence par les cycles invites (minuteur, VSync), saut des "
            "periodes d'inactivite (WFI).",
            "tests unitaires Scheduler*"},
    Feature{"Machine experimentale", "Peripheriques de test", S::Implemented,
            "Console de debogage, minuteur, controleur video 320x180, registres de manette, infos systeme.",
            "tests d'integration Machine*"},
    Feature{"Machine experimentale", "Format de programme .pvx", S::Implemented,
            "Lecture validee (bornes, chevauchements, permissions) et ecriture.", "tests ProgramImage*"},
    Feature{"Execution", "Execution cadencee multi-thread", S::Implemented,
            "Thread d'emulation cadence sur une frequence invitee cible, pause, pas a pas, mesures reelles.",
            "tests ExecutionController*"},
    Feature{"Outils", "Journalisation", S::Implemented, "Console, fichier et tampon memoire (console de logs).",
            "tests Logger*"},
    Feature{"Outils", "Configuration INI", S::Implemented, "Lecture/ecriture, validation et correction des valeurs.",
            "tests Config*"},
    Feature{"Outils", "Mesures de l'hote", S::Implemented,
            "Utilisation CPU et memoire du processus, informations systeme, extensions x86 (CPUID).",
            "tests HostMetrics* (verifications de coherence)"},
    // --- Host integration ------------------------------------------------------------------
    Feature{"Rendu", "Rendu Vulkan", S::Experimental,
            "Affichage du framebuffer invite et d'une scene de test via QVulkanWindow, mesure GPU par "
            "requetes timestamp.",
            "verifie manuellement sur Vulkan logiciel (llvmpipe) ; GPU reels non testes par le projet"},
    Feature{"Rendu", "Rendu logiciel de repli", S::Experimental, "Affichage via QPainter si Vulkan est indisponible.",
            "verifie manuellement"},
    Feature{"Entrees", "Manettes SDL3 (Xbox, DualSense...)", S::Experimental,
            "Detection, boutons, axes, vibration et LED via SDL3, transmis aux registres de la machine.",
            "compile et initialise ; aucune manette physique testee par le projet"},
    Feature{"Entrees", "Clavier comme manette", S::Experimental, "Fleches, Z/X/A/S, Entree, Retour arriere.",
            "verifie manuellement"},
    // --- Real PS5 emulation -------------------------------------------------------------------
    Feature{"PS5", "Processeur x86-64 (AMD Zen 2)", S::Absent,
            "Aucune execution de code x86-64. Piste etudiee : execution native + interception (voir roadmap).", "-"},
    Feature{"PS5", "Chargeur d'executables ELF", S::Absent, "Les ELF sont seulement identifies (FileProbe).",
            "tests FileProbe*"},
    Feature{"PS5", "Noyau / systeme d'exploitation invite", S::Absent, "Aucun appel systeme PS5 emule.", "-"},
    Feature{"PS5", "GPU AMD RDNA 2", S::Absent,
            "Aucun processeur de commandes ni recompilation de shaders. Le rendu Vulkan actuel n'affiche que "
            "le framebuffer de la machine experimentale.",
            "-"},
    Feature{"PS5", "Audio, stockage SSD, reseau", S::Absent, "Non commences.", "-"},
    Feature{"PS5", "Jeux commerciaux PS5", S::Absent,
            "Aucun jeu PS5 ne peut etre lance. Aucune compatibilite n'est revendiquee.", "-"},
    // --- Deliberate limits -------------------------------------------------------------------------
    Feature{"Limites", "Dechiffrement / contournement DRM", S::OutOfScope,
            "Le projet ne dechiffre aucun executable et n'utilise aucune cle proprietaire.", "-"},
    Feature{"Limites", "PSN, firmware proprietaire", S::OutOfScope,
            "Aucune connexion aux services Sony, aucun identifiant stocke, aucun firmware embarque.", "-"},
};
}  // namespace

std::span<const Feature> features() { return kFeatures; }

}  // namespace ps5v::compat
