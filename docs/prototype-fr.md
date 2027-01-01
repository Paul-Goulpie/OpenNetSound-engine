# Prototype : C ou Rust

*[English version](prototype.md)*

L'ADR-0002 laisse ouvert le langage du moteur audio, C (C11) ou Rust, à choisir sur un
prototype. Le critère est le **comportement temps réel mesuré** sur la carte : xruns en
charge avec des périodes de 4 frames × 4, temps passé sur le CPU 1 isolé, et gigue de la
boucle audio.

## Méthode

Le même cœur temps réel est écrit dans les deux langages, sans dépendance à l'OS (C11
freestanding, Rust `no_std`), pour rester portable sur le Cortex-M4 (ADR-0006) :

| Module | Rôle |
|--------|------|
| `rtp` | lecture et construction RTP, L16 et L24, flux mono (ADR-0004) |
| `jitter_buffer` | jitter buffer et récupération d'horloge : dérive de l'émetteur en ppm |
| `asrc` | rééchantillonneur de chaque flux reçu, cubique (Catmull-Rom), piloté par la dérive (ADR-0003) |
| `matrix` | matrice de gains : entrées = voies de capture + flux reçus, sorties = voies de lecture + flux envoyés (ADR-0011) |
| `spsc` | file sans verrou de datagrammes entre le thread réseau et le thread audio |
| `engine` | une période : capture, flux reçus, matrice, lecture, flux envoyés |

Le jitter buffer et le parseur RTP viennent des projets STM32 du même auteur ; la version C
fait référence, la version Rust en est une traduction, vérifiée par les mêmes tests.

Chaque langage reçoit ensuite sa couche plate-forme, écrite de la même façon :

- thread audio, `SCHED_FIFO`, sur le CPU 1 (isolé) : ALSA `hw`, 4 frames × 4, flux qui ne
  s'arrêtent jamais (comme `ons-latency -k`), une lecture bloquante et une écriture par
  période ; au début d'une période il prend les paquets reçus dans la file, lance le cœur,
  et met en file les paquets à envoyer ;
- thread réseau, priorité temps réel sous celle de l'audio, sur le CPU 0 : sockets UDP,
  réception vers la file, envoi depuis la file.

## Mesures

Sur la carte, avec les réglages de l'image (PREEMPT_RT, CPU 1 isolé, interruptions audio sur
le CPU 0), pour chaque langage :

- charge du cœur : 8 flux reçus et 8 flux envoyés, L24, paquets de 1 ms (les paquets de
  250 µs prévus : voir l'étape 3), matrice 16 × 16 pleine ; flux venant d'un ordinateur (sa
  propre horloge : la récupération de dérive travaille) et renvoyés vers lui ;
- périodes de 4 frames × 4 (le choix de l'ADR-0002) et 16 × 2 (4 fois moins d'appels ALSA) ;
- 10 min au repos et 10 min sous écritures NAND, comme les mesures de l'ADR-0002 ;
- résultats : xruns et périodes perdues, temps CPU 1 (total et par période, distribution
  du temps de traitement), gigue de réveil du thread audio, taille du binaire.

## Étapes

1. Cœur temps réel en C et ses tests sur PC (fait).
2. Le même cœur en Rust, les mêmes tests (fait).
3. Couches plate-forme (ALSA, sockets, threads) dans les deux langages, recettes Yocto, un
   générateur de flux sur l'ordinateur (fait).
4. Mesures sur la carte, choix, décision dans l'ADR-0002.

## Résultats

### Étape 1 : cœur C, tests sur PC

- rééchantillonneur : SNR de 154 dB à 0 ppm, 92 dB à ±250 ppm (sinus à 1 kHz) ;
- flux reçu (simulation : émetteur avec sa propre horloge, gigue réseau, pertes,
  réordonnancement, coupures, redémarrage de l'émetteur) : dérive retrouvée à quelques ppm
  près, aucun sous-remplissage, aucun glitch une fois accroché, latence tenue sur sa cible
  (1 ou 2 ms) ;
- engine : flux reçu joué avec un SNR de 140 dB, 4000 paquets envoyés depuis la capture
  sans aucun écart ;
- compilation pour le Cortex-M4 (`arm-none-eabi-gcc`, FPU simple précision) : environ 6 Kio
  de code.

### Étape 2 : cœur Rust

- crate `ons-core`, `no_std`, sans allocation, sans `unsafe` sauf dans la file sans verrou ;
  seule dépendance : `libm` (calcul en simple précision sans la bibliothèque standard) ;
- les mêmes tests, avec la même suite pseudo-aléatoire : les deux cœurs donnent **exactement
  les mêmes échantillons** dans chaque scénario et dans le test de l'engine (`make compare` :
  mêmes empreintes des sorties), donc les mesures sur la carte comparent les langages, pas
  deux algorithmes ;
- compilation pour le Cortex-M4 (`thumbv7em-none-eabihf`) : environ 8 Kio de code, contre
  6 Kio pour le C (`libm` compris).

### Étape 3 : couches plate-forme, premiers essais sur la carte

- `ons-engine-c` et `ons-engine-rs` (recettes dans meta-opennetsound, `recipes-test`), mêmes
  threads, mêmes options, même rapport ; les deux appellent libasound de la même façon
  (alsa-sys côté Rust). Binaires strippés : 26 Kio en C, 302 Kio en Rust (bibliothèque
  standard liée statiquement) ;
- `ons-streamgen` sur le PC envoie les flux et vérifie ceux qui reviennent ;
- sous PREEMPT_RT, la réception du pilote réseau tourne dans ses threads d'interruption
  (`SCHED_FIFO` 50) : le thread réseau doit rester en dessous (40 par défaut), au-dessus il
  affame la réception ;
- **le CPU 0 ne tient pas 8 + 8 flux en paquets de 250 µs** (64 000 paquets/s) : environ
  21 000 paquets/s envoyés au plus, et la réception seule le sature (datagrammes jetés par
  le noyau). En paquets de 1 ms (16 000 paquets/s, le défaut AES67), rien n'est perdu ; la
  charge du cœur par échantillon est la même, la comparaison se fait donc en paquets de
  1 ms. La réception par lots (une socket, `recvmmsg`) est laissée à `onsd` ;
- **en 4 × 4, la plate-forme prend l'essentiel du CPU 1** : sans aucun flux, le thread audio
  en occupe déjà 73 % (trois appels ALSA toutes les 83 µs). Avec 8 + 8 flux et la matrice
  pleine, il atteint 95 à 98 %, avec quelques périodes en retard toutes les 10 s, dans les
  deux langages. En 16 × 2, la même charge prend environ 50 % du CPU 1 ;
- temps du cœur seul par période, 8 + 8 flux, matrice pleine, essais de 10 s (moyennes) :
  4 × 4, 34 µs en C et 37 µs en Rust ; 16 × 2, 103 µs en C et 115 µs en Rust.

### Étape 4 : mesures sur la carte

10 min par essai, 8 + 8 flux, L24, paquets de 1 ms, matrice 16 × 16 pleine, flux venant du
PC et renvoyés vers lui ; écritures NAND comme pour l'ADR-0002 (`dd` de 4 Mio + `sync` en
boucle). Périodes en retard après le démarrage (les premières périodes après le démarrage
sont comptées à part : une à trois par essai, dans les deux langages).

| Périodes | Charge | Langage | CPU 1 | Cœur, moyenne / 99,99 % / max | Réveil, 99,99 % / max | Réveils > 1 ms | Périodes en retard |
|---|---|---|---|---|---|---|---|
| 4 × 4 | repos | C | 94,1 % | 33,8 / 92 / 133 µs | 76 µs / 19,7 ms | 3 | 2 |
| 4 × 4 | repos | Rust | 97,8 % | 37,5 / 104 / 183 µs | 86 µs / 26,2 ms | 7 | 23 |
| 4 × 4 | NAND | C | 95,1 % | 34,2 / 96 / 167 µs | 103 µs / 2,7 ms | 17 | 1 |
| 4 × 4 | NAND | Rust | 97,9 % | 38,1 / 89 / 189 µs | 101 µs / 2,6 ms | 17 | 7 |
| 16 × 2 | repos | C | 48,0 % | 102,4 / 156 / 189 µs | 101 / 152 µs | 0 | **0** |
| 16 × 2 | repos | Rust | 53,0 % | 114,5 / 190 / 265 µs | 110 / 163 µs | 0 | **0** |
| 16 × 2 | NAND | C | 51,2 % | 106,4 / 189 / 215 µs | 139 / 212 µs | 0 | **0** |
| 16 × 2 | NAND | Rust | 56,5 % | 118,3 / 215 / 269 µs | 129 / 209 µs | 0 | **0** |

- le réseau a tout porté : environ 4,8 millions de paquets dans chaque sens par essai, les
  flux renvoyés arrivent au PC sans perte (sauf 2 paquets par flux lors d'une période en
  retard, 4 × 4, C, écritures NAND) ; la carte jette quelques dizaines à quelques centaines
  de datagrammes par essai, sa file de réception pleine pendant le blocage du démarrage ;
- **4 × 4 est saturé dans les deux langages** : 94 à 98 % du CPU 1, périodes en retard et
  réveils de plusieurs millisecondes ; il ne tient pas cette charge, quel que soit le
  langage ;
- **16 × 2 la tient dans les deux langages**, sans aucune période en retard, au repos comme
  sous écritures NAND, avec la moitié du CPU 1 ;
- **le cœur Rust coûte environ 11 % de plus que le C** (114,5 contre 102,4 µs par période
  16 × 2, 5 points de CPU 1), avec des queues plus longues (max 269 contre 215 µs) ; la gigue
  de réveil est la même, elle tient à la plate-forme.

### Après la décision : cœur C optimisé, périodes plus courtes

L'ADR-0002 a retenu le C et 16 × 2. Le cœur C a ensuite été optimisé, avec des sorties
identiques au bit près : la matrice somme les entrées d'une sortie en registres, quatre
trames par instruction NEON ; le tampon de gigue garde son état en variables locales dans
ses boucles par échantillon. `bench_core` (`make bench`, à lancer sur la carte) mesure le
cœur sans ALSA ni sockets : 85 à 45 µs par période de 16 trames avec 8 + 8 flux et une
matrice pleine, 28,6 à 18,2 µs à 4 trames. Le rééchantillonneur reste à environ 77 cycles
par échantillon, limité par le débit du VFP du Cortex-A7 ; seul NEON le ferait baisser.

Même protocole qu'à l'étape 4, C seulement, cœur optimisé :

| Périodes | Charge | CPU 1 | Cœur, moyenne / 99,99 % / max | Réveil, 99,99 % / max | Périodes en retard |
|---|---|---|---|---|---|
| 16 × 2 | repos | 35,7 % | 61,9 / 112 / 130 µs | 114 / 182 µs | 0 |
| 16 × 2 | NAND | 39,0 % | 66,0 / 143 / 169 µs | 148 / 250 µs | 2 |
| 12 × 2 | repos | 43,1 % | 51,5 / 104 / 138 µs | 96 / 164 µs | 1 |
| 12 × 2 | NAND | 46,0 % | 54,2 / 124 / 159 µs | 128 / 230 µs | 47 |
| 10 × 2 | repos | 50,2 % | 49,3 / 104 / 160 µs | 100 / 158 µs | 78 |
| 10 × 2 | NAND | 53,3 % | 51,2 / 122 / 192 µs | 109 / 243 µs | 278 |

- le temps CPU n'est plus la limite : 16 × 2 passe de 48-51 % à 36-39 % du CPU 1, 10 × 2
  reste vers la moitié ;
- **12 × 2 et 10 × 2 manquent leur échéance** (environ 8 et 6 trames après la FIFO du SAI,
  167 et 125 µs) : réveil, appels ALSA et cœur ensemble la dépassent. Ne donner au cœur
  que 2 paquets reçus au plus par période, pour étaler les rafales des paquets de 1 ms,
  n'aide pas (316 périodes en retard en 10 × 2 sous écritures NAND) ;
- 16 × 2 garde une marge, mais pas large : 2 périodes en retard en 10 min sous écritures
  NAND, réveils jusqu'à 250 µs, son échéance.

Où passe le reste du temps, par période : 5 ioctl (`READI`, `WRITEI` et 3 `SYNC_PTR`, car
le noyau ne laisse pas alsa-lib mapper l'état et le contrôle du PCM sur ARM 32 bits),
environ 5 µs chacun, soit environ 50 µs par période quelle que soit sa taille. Chaque
appel système paie aussi le suivi de contexte de `nohz_full` sur le CPU 1, et
`clock_gettime` est un appel système de 1 µs : le noyau utilise le compteur physique du
timer de l'architecture, et le vDSO ARM 32 bits ne lit que le virtuel.

Les réveils de plusieurs millisecondes n'apparaissent qu'en 4 × 4, environ une fois par
minute, de 20 à 34 ms, les deux flux arrêtés ensemble. Le bridage temps réel et le fair
server (50 ms par seconde pour les tâches normales sur le CPU 1) sont écartés : avec un
budget de 5 ms, il reste un réveil de 19,7 ms. Les durées, 2 à 3 jiffies avec `HZ=100`,
désignent le contrôle par jiffies de la mise à jour du pointeur ALSA avec un tampon de
333 µs ; le noyau n'a pas ftrace pour le confirmer.

`tools/ons-prof.c` échantillonne ce qui tourne sur un CPU par `perf_event_open`, pour une
carte sans l'outil perf ; sur l'i.MX7D, l'interruption de la PMU ne va qu'au CPU 0, et le
CPU 1 est échantillonné par l'horloge du noyau.
