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
