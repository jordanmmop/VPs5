# Exploitation du matériel du PC (v0.2.0)

PS5 Virtual adapte son fonctionnement au PC sur lequel il tourne. Tout ce qui est décrit ici est
implémenté ; les limites de validation sont indiquées en fin de document.

## Ce qui est utilisé

| Composant | Utilisation |
|---|---|
| **Processeur** | La machine invitée peut avoir 1 à 8 cœurs. Chaque cœur invité s'exécute sur **son propre thread hôte**, en parallèle. Les threads sont placés de préférence sur les cœurs **performants** (les cœurs économes des processeurs hybrides Intel ne sont pas utilisés), un cœur physique est laissé à l'interface, au rendu et au système. |
| **Threads** | Priorité « au-dessus de la normale » (réglable), sortie du mode économie d'énergie de Windows 11 (EcoQoS), nom visible dans les profileurs (`PS5V-coeur0`…), cœur préféré indiqué au planificateur (ou affinité stricte en option). Résolution des minuteries de 1 ms pendant l'exécution. |
| **Mémoire vive** | RAM invitée dimensionnée selon la mémoire libre (jusqu'à 1 Gio, maximum de la machine expérimentale). Elle est réservée au système mais ne consomme de la mémoire physique que lorsqu'elle est réellement utilisée ; elle est rendue au système à chaque redémarrage du programme. Pages larges et verrouillage en option. |
| **Carte graphique** | Rendu Vulkan sur le GPU choisi : par nom, ou automatiquement (GPU dédié en priorité, puis le plus de mémoire dédiée). Sur les portables à deux GPU, l'exécutable demande le GPU haute performance aux pilotes NVIDIA Optimus et AMD PowerXpress. Temps GPU mesuré par requêtes timestamp. |

## Profil automatique

Au premier lancement (aucun fichier de configuration), puis à la demande depuis la page **Matériel**
(« Mesurer ce PC et proposer un profil »), PS5 Virtual :

1. **mesure** la vitesse de l'interpréteur sur un cœur de votre processeur (0,3 à 0,5 s) ;
2. lit la **topologie** du processeur (cœurs physiques / logiques, performants / économes) ;
3. lit la **mémoire libre** et liste les **périphériques Vulkan** ;
4. propose : nombre de cœurs invités = cœurs performants − 1 (1 à 8) ; horloge invitée = 60 % de la
   vitesse mesurée (10 à 1000 MHz) ; RAM invitée 64 Mio à 1 Gio ; pages larges si la mémoire libre le
   permet ; meilleur GPU ; priorité et économie d'énergie.

Chaque décision est expliquée (page Matériel, journal, `ps5v-cli sysinfo`). Tous les réglages restent
modifiables dans *Configuration… → Matériel de ce PC*.

## Mesures

`ps5v-cli bench --cores N` exécute le même programme sur 1 cœur puis sur N cœurs en parallèle et affiche
l'accélération réellement obtenue. Valeurs mesurées sur la machine de développement (Xeon 2,1 GHz,
4 threads, Linux, build Release) :

| Configuration | Débit mesuré | Accélération |
|---|---|---|
| 1 cœur invité | ≈ 127 MIPS | ×1 |
| 3 cœurs invités (quantum 10 000 cycles) | ≈ 320 MIPS | ×2,5 |
| 4 cœurs invités | ≈ 330 MIPS | ×2,6 (le 4ᵉ cœur hôte est partagé avec le système) |

La synchronisation des cœurs utilise une barrière qui attend activement ~50 µs avant de se bloquer : avec
la barrière standard (blocage immédiat dans le noyau), le même test plafonnait à ×1,5.

Les pages **Matériel** et **Performances** affichent en direct, pour chaque cœur invité, ses instructions
par seconde et la charge de son thread hôte.

## Réglages Windows utiles

- **Pages larges** : Windows ne les accorde qu'aux comptes ayant le droit *Verrouiller les pages en
  mémoire* (`secpol.msc` → Stratégies locales → Attribution des droits utilisateur), puis une reconnexion.
  Sans ce droit, PS5 Virtual utilise des pages normales et l'indique.
- **Mode d'alimentation** : choisir « Performances optimales » dans les paramètres Windows. PS5 Virtual
  demande déjà à Windows de ne pas brider ses threads d'émulation.
- **Portables à deux GPU** : si le GPU dédié n'est toujours pas utilisé, l'associer à `PS5Virtual.exe` dans
  *Paramètres → Affichage → Graphiques*.

## Limites
- Ces optimisations accélèrent la **machine expérimentale PVX-1**. Elles ne permettent pas d'exécuter des
  logiciels PS5, qui nécessitent un processeur x86-64, un système et un GPU émulés (voir `roadmap.md`).
- Les appels Windows (topologie `GetLogicalProcessorInformationEx`, `SetThreadInformation`,
  `SetThreadIdealProcessor`, pages larges, `VirtualLock`) sont **compilés et vérifiés par compilation
  croisée**, mais n'ont pas été **exécutés** sur un PC Windows par le projet ; ils sont décrits comme
  expérimentaux dans la page Fonctionnalités. Chaque refus du système est signalé, jamais masqué.
- Les cœurs invités se synchronisent tous les 10 000 cycles (réglable : `[cpu] smp_quantum`). Entre deux
  synchronisations, les cœurs secondaires ne voient le temps des périphériques qu'à cette précision ; seul
  le cœur 0 reçoit les interruptions.
- Au-delà de 64 processeurs logiques (plusieurs groupes Windows), le placement des threads n'est pas appliqué.
