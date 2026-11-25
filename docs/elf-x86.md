# ELF64 et x86-64 : analyse statique (v0.3.0)

Cette étape prépare l'exécution de code x86-64 — le jeu d'instructions du processeur de la PS5 — sans
encore l'exécuter. Elle se compose de quatre éléments, chacun vérifié par des tests exécutés :

| Élément | Où | Vérification |
|---|---|---|
| Programmes x86-64 de test, compilés avec Clang/LLD | `tests/x86/` | binaires reproductibles à l'octet près, listings `llvm-objdump` versionnés |
| Chargeur ELF64 (refus explicite de tout fichier chiffré) | `src/loader/` | `ElfLoaderTest` (8 tests), `FileProbeTest`, tests CLI |
| Décodeur / désassembleur x86-64 (Zydis 4.1.1) | `src/x86/` | `X86DisassemblerTest` : 1 870 instructions comparées à `llvm-objdump` |
| Mémoire invitée étendue à 64 bits (47 bits utiles) | `src/emulator/memory/` | `GuestMemoryTest` (cas au-delà de 4 Gio) |

**Suite (v0.4)** : ces programmes sont désormais exécutés par un interpréteur x86-64 et comparés à
l'exécution native, voir [x86-interpreter.md](x86-interpreter.md). Aucun exécutable PS5 n'est pris en charge.

## 1. Programmes de test x86-64

Sources C autonomes (sans libc, sans SDK) dans `tests/x86/src/`, compilés par
`scripts/build-x86-tests.sh` en deux variantes chacun :

| Programme | Ce qu'il exerce |
|---|---|
| `hello` | appel système de sortie, chaîne en `.rodata` |
| `fibonacci` | boucles, divisions par constante (`mulx`, BMI2), pile |
| `relocations` | tables globales de pointeurs → relocations `R_X86_64_RELATIVE` en PIE, `.data`, `.bss` |
| `simd` | AVX2 / FMA (`vfmadd231ps`, `vbroadcastss`…), données alignées sur 32 octets |
| `benchmark` (v0.4) | charge de mesure : crible d'Ératosthène, hachage 64 bits, produit scalaire vectorisé |
| `fault`, `spin` (v0.4) | écriture à une adresse non mappée ; boucle infinie (arrêt par budget / délai) |

- `*-static.elf` : `ET_EXEC`, adresses fixes (base 0x200000 de `ld.lld`).
- `*-pie.elf` : `ET_DYN` sans chargeur dynamique (`-pie --no-dynamic-linker`), relogeable.

Options : `--target=x86_64-unknown-none-elf -march=znver2 -O2 -ffreestanding -nostdlib`, sans tables de
déroulement, sans `build-id` ni identification du compilateur, chemins neutralisés
(`-ffile-prefix-map`). Résultat **reproductible** : une nouvelle exécution du script produit des fichiers
identiques (vérifié par SHA-256). Chaîne utilisée : Clang / LLD 18.1.3 (`tests/x86/bin/TOOLCHAIN.txt`).

Les binaires et les listings de référence sont versionnés : compiler et tester PS5 Virtual ne demande ni
Clang ni LLVM. Après modification d'une source : `bash scripts/build-x86-tests.sh`.

**ABI de test** (`tests/x86/src/ps5v_test_abi.h`) : `syscall` avec le numéro dans `rax`, l'argument dans
`rdi` ; 0 = `exit`, 1 = `putchar`, 2 = `puts`. C'est une convention **inventée pour le projet** (les
mêmes services que la machine PVX-1) ; ce n'est **pas** l'ABI de la PS5, qui n'est pas documentée
publiquement.

## 2. Chargeur ELF64 (`src/loader/ElfLoader`)

`parseElf64()` valide le fichier (sans jamais lire hors du tampon) ; `mapIntoMemory()` le place dans une
`GuestMemory`.

**Accepté** : ELF64, little-endian, `EM_X86_64`, `ET_EXEC` ou `ET_DYN` ; segments `PT_LOAD` (BSS mise à
zéro), droits R/W/X par page (union des segments partageant une page), relocations `R_X86_64_RELATIVE`
(table `DT_RELA`), zone `PT_GNU_RELRO` rendue en lecture seule après les relocations (comme le ferait un
chargeur dynamique). Un PIE est chargé par défaut à `0x8_0000_0000`, au-dessus de 4 Gio.

**Refusé avec un message explicite** (extraits) :

| Cas | Message |
|---|---|
| Pas de signature `7F 'ELF'` (fichier chiffré, signé, conteneur de type SELF, autre format) | « refuse : ce n'est pas un ELF en clair… les executables signes ou chiffres… ne seront jamais dechiffres » |
| ELF 32 bits, big-endian, autre architecture (AArch64…) | classe / ordre / machine nommés |
| Objet non lié (`ET_REL`), `PT_INTERP`, `DT_NEEDED` | « fichier objet non lié », « demande un chargeur dynamique », « dépend de bibliothèques dynamiques » |
| `DT_REL`, `DT_RELR`, relocations PLT, autres types (`R_X86_64_GLOB_DAT`…) | type de relocation nommé |
| Segments qui se chevauchent, point d'entrée hors d'un segment exécutable, tailles incohérentes | adresse fautive indiquée |
| Collision avec une zone déjà mappée | aucune page modifiée (vérification préalable) |

Limites de sécurité sur les fichiers non fiables : 256 Mio par fichier, 256 en-têtes de programme, 1 Gio
par segment, 4 Gio d'étendue, 10⁶ relocations. Les fichiers tronqués à chaque longueur possible sont
testés (aucun plantage).

## 3. Décodeur x86-64 (`src/x86/X86Disassembler`)

Bibliothèque **Zydis 4.1.1** (MIT, décodeur et formateur uniquement, encodeur désactivé), téléchargée par
CMake à une version épinglée. Choix : décodeur maintenu, complet (jusqu'à AVX-512), sans dépendance,
largement utilisé ; écrire un décodeur x86-64 maison exact est un travail de plusieurs mois sans valeur
ajoutée à ce stade.

Réglages du formateur, choisis pour être comparables à `llvm-objdump -M intel` : tailles d'opérande
explicites (`qword ptr`), adresses relatives à `rip` gardées relatives, hexadécimal en minuscules sans
remplissage, immédiats étendus en signé (`and rcx, -0x80`), pas de taille sur l'opérande de `lea`, `nop`
multi-octets avec un seul opérande. Les cibles de branchement sont calculées à l'adresse invitée réelle
(PIE chargé au-dessus de 4 Gio inclus). Un octet indécodable est affiché `.byte 0xNN` et le décodage
reprend à l'octet suivant.

### Comparaison avec llvm-objdump

Le test `X86DisassemblerTest.MatchesLlvmObjdumpOnEveryTestProgram` désassemble les 8 programmes et compare
chaque instruction au listing de référence produit par `llvm-objdump` 18 :

- **adresse et longueur** : identiques pour les **1 870 instructions** (même découpage du flot) ;
- **texte** : 1 451 instructions identiques au caractère près (espaces mis à part) ; les **419** autres
  ne diffèrent que par des conventions d'écriture, toutes recensées :

| Différence de présentation | Nombre | Exemple Zydis / llvm-objdump |
|---|---|---|
| Échelle `*1` écrite explicitement | 255 | `[rax+rcx*1]` / `[rax + rcx]` |
| Synonymes de condition (même opcode) | 148 | `jz` / `je`, `jnb` / `jae`, `jnz` / `jne` |
| Préfixe de segment sans effet en mode 64 bits (Intel SDM vol. 1, 3.3.7.1) | 31 | `nop word ptr [rax+rax*1]` / `nop word ptr cs:[rax + rax]` |
| Ordre `index*échelle` | 10 | `[rsi+rsi*4]` / `[rsi + 4*rsi]` |
| `movabs` (mov 64 bits immédiat) | 6 | `mov rbx, -0x33…` / `movabs rbx, -0x33…` |

La normalisation du test n'efface **que** ces conventions ; un second test vérifie qu'elle conserve toute
vraie différence (registre, taille, valeur, condition). Autres tests : cibles de branchement à l'adresse
invitée, octets invalides ou instruction tronquée, 64 Kio d'octets aléatoires (aucun plantage, toute
l'entrée couverte, longueurs 1 à 15).

Note : le tag `v4.1.1` de Zydis déclare encore la version 4.1.0 dans `Zydis.h` ; PS5 Virtual affiche la
version de la source épinglée (4.1.1).

## 4. Mémoire invitée 64 bits

Espace d'adressage invité de **47 bits** (128 Tio, comme l'espace utilisateur x86-64 canonique) :

- sous 4 Gio : table à deux niveaux (inchangée, chemin rapide de la machine PVX-1) ;
- au-delà : table radix à quatre niveaux (512 entrées par niveau), allouée à la demande ;
- mêmes garanties partout : droits R/W/X par page, page 0 piégée, accès à cheval sur deux pages
  vérifiés avant écriture, MMIO, fautes mémorisées par thread ; une adresse ≥ 2⁴⁷ est « hors de l'espace
  d'adressage invité ».

Vitesse de l'interpréteur PVX-1 (`ps5v-cli bench --cores 1`, Release, Xeon 2,1 GHz de développement) :
126 à 131 MIPS sur trois mesures, contre ~127 MIPS en v0.2.0 — pas de ralentissement mesurable, le chemin
sous 4 Gio étant inchangé.

## 5. Utilisation

```bash
ps5v-cli probe  tests/x86/bin/relocations-pie.elf        # identification + validation par le chargeur
ps5v-cli elf    tests/x86/bin/relocations-pie.elf --load # en-têtes, segments, relocations, carte mémoire
ps5v-cli x86dis tests/x86/bin/simd-static.elf            # désassemblage (format proche de llvm-objdump)
ps5v-cli x86dis tests/x86/bin/hello-pie.elf --base 0x800000000 --max 20
```

Interface : page **Analyse x86-64** (liste des programmes de test copiés dans `<exe>/x86-tests`, bouton
*Ouvrir un fichier ELF…*, résumé, carte mémoire effective, listing). Option `PS5Virtual --analyze <fichier>`.
