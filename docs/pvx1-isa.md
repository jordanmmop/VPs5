# PVX-1 — processeur pédagogique et machine expérimentale

> PVX-1 est un jeu d'instructions **inventé pour PS5 Virtual**. Ce n'est pas le processeur de la PS5
> (AMD Zen 2, x86-64). Il sert à développer et tester l'infrastructure d'émulation.

## Registres
- `r0`…`r15` : 64 bits. `r15` = `sp` (pile descendante, utilisée par `PUSH/POP/CALL/RET` et les interruptions).
  Aucun registre n'est câblé à zéro.
- `PC` : 64 bits, aligné sur 4 octets (sinon exception `VEC_MISALIGNED_PC`).
- Registres de contrôle (`MTCR crN, rs` / `MFCR rd, crN`) :

| n | Nom | Rôle |
|---|---|---|
| 0 | `CR_IVT` | adresse de la table des vecteurs (32 entrées de 8 octets ; 0 = aucune) |
| 1 | `CR_STATUS` | bit 0 = interruptions autorisées (IE) |
| 2 | `CR_CAUSE` | dernier vecteur pris |
| 3 | `CR_FAULT_ADDR` | adresse fautive (faute mémoire) |
| 4 | `CR_EPC` | PC de l'instruction ayant causé la dernière exception |
| 5 | `CR_CORE_ID` | numéro du cœur (lecture seule) |

## Encodage (mots de 32 bits little-endian)

```
31      24 23  20 19  16 15  12 11           0
| opcode  |  A   |  B   |  C   |  (imm16 bas)  |   formats registre / immédiat (imm16 = bits 15..0)
| opcode  |          décalage signé 24 bits     |   JMP / CALL (en mots, relatif à PC+4)
```

## Instructions (cycles de base ; branche prise : +1)

| Groupe | Instructions |
|---|---|
| Contrôle | `NOP` 1, `HALT` 1, `BRK` 1 (arrêt reprenable), `WFI` 1, `EI` 1, `DI` 1, `IRET` 3, `RET` 2, `SYSCALL n` 4+ |
| Transferts | `MOV rd, rs`, `LI rd, simm16`, `LUI rd, imm16` (`rd = imm16 << 16`), `MTCR`, `MFCR` 2 |
| ALU registre | `ADD SUB AND OR XOR SHL SHR SAR SLT SLTU` 1, `MUL` 3, `DIVU REMU DIV REM` 12 (division par 0 → exception) |
| ALU immédiat | `ADDI SLTI` (imm signé), `ANDI ORI XORI` (imm non signé), `SHLI SHRI SARI` (0..63), `NOT NEG` |
| Mémoire | `LD8 LD16 LD32 LD64 rd, [rs+off]` (extension par zéros), `ST8 ST16 ST32 ST64 rv, [rs+off]` 2 |
| Branches | `BEQ BNE BLT BGE` (signés), `BLTU BGEU` (non signés) `ra, rb, cible` (±32 Ki mots) |
| Sauts | `JMP cible`, `CALL cible` (±8 Mi mots), `JR rs`, `CALLR rs`, `PUSH rs`, `POP rd` |

`DIV`/`REM` de `INT64_MIN` par −1 : résultat `INT64_MIN` / 0 (défini). Les décalages par registre prennent
la valeur modulo 64.

Pseudo-instructions de l'assembleur : `LA`/`LI32 rd, imm32` (`LUI`+`ORI`, valeur 0..0xFFFFFFFF),
`LI64 rd, imm64` (6 instructions).

## Multi-cœurs (SMP)

La machine peut avoir 1 à 8 cœurs (`[cpu] cores`). Le cœur 0 démarre au point d'entrée ; les autres sont
**en attente** jusqu'à ce que le cœur 0 les démarre via le contrôleur SMP (`0xF0006000`) :

| Registre | Rôle |
|---|---|
| `+0x00` `SMP_CORE_COUNT` (r) | nombre de cœurs |
| `+0x08` `SMP_START_PC` (rw) | adresse de départ du prochain cœur démarré |
| `+0x10` `SMP_START_SP` (rw) | pile du prochain cœur démarré |
| `+0x18` `SMP_START` (w : numéro du cœur ; r : masque des cœurs démarrés) | démarre un cœur |
| `+0x20` `SMP_WAKE` (w : masque) | réveille les cœurs en `WFI` |

`MFCR rd, cr5` (`CR_CORE_ID`, lecture seule) donne le numéro du cœur. Les demandes SMP prennent effet à la
synchronisation suivante (fin du quantum). Seul le cœur 0 reçoit les interruptions.

Instructions de synchronisation (adresse alignée sur 8 octets, page R+W de RAM, sinon faute mémoire) :

| Instruction | Effet |
|---|---|
| `AMOADD rd, rv, [rb]` | `rd = [rb]; [rb] += rv` (atomique) |
| `AMOSWAP rd, rv, [rb]` | `rd = [rb]; [rb] = rv` |
| `CAS rd, rv, [rb]` | si `[rb] == rd` alors `[rb] = rv` ; `rd` reçoit l'ancienne valeur (succès si inchangé) |
| `FENCE` | barrière mémoire complète |
| `PAUSE` | indication d'attente active (instruction `pause` de l'hôte) |

Exemple complet : `tests/homebrew/smp_parallel_sum.pvxasm`.

## Exceptions et interruptions

| Vecteur | Cause |
|---|---|
| 0 | opcode non défini, registre de contrôle inexistant |
| 1 | faute mémoire (non mappé, protection, hors de l'espace d'adressage 47 bits) |
| 2 | division par zéro |
| 3 | PC non aligné |
| 16 + n | ligne d'interruption n (0 minuteur, 1 VSync, 2 manette) |

Entrée dans un gestionnaire : empile le PC de retour puis `CR_STATUS`, met IE à 0, saute à l'entrée
d'IVT. `IRET` dépile `CR_STATUS` puis le PC. Pour une exception, le PC empilé est celui de l'instruction
fautive (le gestionnaire peut l'avancer de 4 : voir `tests/homebrew/exception_handler.pvxasm`). Sans
gestionnaire, le CPU passe à l'état *faute* et un rapport complet est produit. Les interruptions sont
« de niveau » : le gestionnaire doit acquitter la ligne (`INTC_ACK`) avant `IRET`.

## Carte mémoire de la machine expérimentale

| Adresse | Contenu |
|---|---|
| `0x00000000` | page 0 inaccessible (piège pointeur nul) |
| `0x00001000`… | RAM (16 Mio par défaut), programmes chargés à `0x00010000`, pile au sommet de la RAM |
| `0x40000000` | framebuffer 320×180, pixels `0xAARRGGBB` (alpha ignoré) |
| `0xF0000000` | console : `+0` écrire un octet, `+8` octets écrits |
| `0xF0001000` | minuteur : `+0` CTRL (bit0 marche, bit1 IRQ, bit2 périodique), `+8` période (cycles ≥ 16), `+0x10` expirations |
| `0xF0002000` | interruptions : `+0` en attente, `+8` masque, `+0x10` acquittement, `+0x18` total levées |
| `0xF0003000` | vidéo : `+0` CTRL (bit0 affichage, bit1 IRQ VSync), `+8` VSync, `+0x10/0x18` largeur/hauteur, `+0x20` adresse FB, `+0x28` images présentées |
| `0xF0004000` | manette : `+0` boutons, `+8/0x10` stick gauche X/Y, `+0x18/0x20` stick droit, `+0x28/0x30` gâchettes, `+0x38` connectée |
| `0xF0005000` | infos système : RAM, fréquence, cycles, rafraîchissement, version, `+0x28` nombre de cœurs |
| `0xF0006000` | contrôleur SMP (voir ci-dessus) |

Bits des boutons (l'assembleur définit `BTN_*` comme **masques**) : 0 South (A/Croix), 1 East (B/Rond),
2 West (X/Carré), 3 North (Y/Triangle), 4 L1, 5 R1, 6 L2, 7 R2, 8 Back/Create, 9 Start/Options, 10 L3,
11 R3, 12 Guide/PS, 13 pavé tactile, 14–17 croix (haut, bas, gauche, droite).

## Appels système (`SYSCALL n`, arguments r1…r3, résultat r0)

| n | Nom | Effet |
|---|---|---|
| 0 | `SYS_EXIT` | termine avec le code r1 |
| 1 | `SYS_PUTCHAR` | écrit l'octet r1 sur la console |
| 2 | `SYS_PUTS` | écrit la chaîne terminée par 0 à l'adresse r1 (≤ 4096 octets) ; r0 = longueur ou −1 |
| 3 / 4 | `SYS_PRINT_INT` / `SYS_PRINT_HEX` | affiche r1 en décimal signé / hexadécimal |
| 5 | `SYS_GET_CYCLES` | r0 = compteur de cycles |
| 6 | `SYS_GET_TIME_US` | r0 = temps invité en µs |
| 7 | `SYS_RANDOM` | r0 = valeur pseudo-aléatoire déterministe (xorshift64*, graine configurable) |

Inconnu : r0 = −1 et avertissement dans le journal.

## Assembleur (`.pvxasm`)

```asm
.title "Exemple"            ; métadonnées affichées par la bibliothèque
.equ N, 10
_start:                     ; point d'entrée par défaut (sinon .entry etiquette)
    LA r1, msg
    SYSCALL SYS_PUTS
    LI r1, 0
    SYSCALL SYS_EXIT
.data                       ; section R+W placée sur la page suivante (.text est R+X)
msg: .asciz "Bonjour\n"
```

Directives : `.text .data .org .equ/.set .entry .title .author .description .align .space .byte .half
.word .dword/.quad .ascii .asciz/.string`. Expressions : `+ - * / % << >> & | ^ ~`, parenthèses,
caractères `'a'`, `0x…`, `0b…`, `.` (adresse courante), symboles ABI prédéfinis (`FB_BASE`, `TIMER_CTRL`,
`INTC_ACK`, `VEC_*`, `SYS_*`, `BTN_*`…). Les erreurs sont signalées avec leur numéro de ligne.

Les programmes de `tests/homebrew/` déclarent leurs résultats attendus (`; @expect-output:`,
`; @expect-exit:`, `; @expect-fault:`, `; @expect-frames:`), vérifiés automatiquement par `ps5v_homebrew_tests`.

## Format binaire `.pvx` v1
En-tête de 32 octets : `"PVX1"`, version (u16), nombre de segments (u16), point d'entrée (u64), longueurs
du titre/auteur/description (3 × u32), réservé (u32). Puis une table de segments (24 octets chacun :
adresse u64, taille fichier u32, taille mémoire u32, permissions u8, 3 octets réservés, décalage u32),
les métadonnées, et les données. Le chargeur vérifie toutes les bornes, les chevauchements de pages, les
permissions et la présence du point d'entrée dans un segment exécutable (`ps5v-cli asm` produit ce format).
