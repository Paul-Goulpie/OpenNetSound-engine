# Moteur audio OpenNetSound

*[English version](README.md)*

Moteur audio temps réel d'OpenNetSound : il échange l'audio de la carte (ALSA) avec des
flux RTP sur le réseau, à travers une matrice de gains, avec une latence d'environ 1 ms
([ADR-0002](https://github.com/Paul-Goulpie/OpenNetSound-yocto/blob/wrynose/docs/adr/0002-latency-budget-and-audio-engine-fr.md)).

Ce dépôt contient pour l'instant le **prototype** qui choisit son langage : le même cœur
temps réel écrit en C et en Rust, lancé par la même couche plate-forme et mesuré sur la
carte. Voir [docs/prototype-fr.md](docs/prototype-fr.md).

## Organisation

```
c/
├── core/          cœur temps réel, C11, sans dépendance à l'OS (portable sur le Cortex-M4)
│   ├── rtp.c      lecture et construction RTP, L16 et L24
│   ├── jitter_buffer.c   jitter buffer et récupération d'horloge (dérive en ppm)
│   ├── asrc.c     rééchantillonneur des flux reçus, cubique, piloté par la dérive
│   ├── matrix.c   matrice de gains
│   ├── spsc.h     file sans verrou entre les threads réseau et audio
│   └── engine.c   une période : capture, flux reçus, matrice, lecture, flux envoyés
├── tests/         tests et simulation sur PC (dérive d'horloge, gigue, pertes, réordonnancement, coupures)
├── linux/         couche plate-forme : programme ons-engine-c (ALSA, UDP, threads, mesures)
├── bench/         bench_core : coût de chaque étape du cœur, lancé sur la carte
└── Makefile       make test, make engine, make bench, make m4 (compilation du cœur pour le Cortex-M4)
rust/
├── core/          le même cœur en Rust (no_std, crate ons-core), traduit de celui en C
│   └── tests/     les mêmes tests sur PC
├── linux/         la même couche plate-forme : programme ons-engine-rs (libasound via alsa-sys)
Makefile           make test, make compare (les deux cœurs donnent les mêmes échantillons), make m4
tools/             ons-streamgen : flux RTP vers la carte et retour, lancé sur le PC ;
                   ons-prof : profil par échantillonnage d'un CPU de la carte (perf_event_open)
docs/              conception du prototype
```

Le parseur RTP et le jitter buffer viennent des projets STM32 d'émetteur et de récepteur RTP
du même auteur, adaptés : échantillons sur 32 bits (L16 et L24), et la dérive retrouvée pilote
un rééchantillonneur au lieu de la période d'un timer de DAC, puisque l'horloge audio de la
carte est fixe (ADR-0003).

## Utilisation

    make test      # tests sur PC des deux cœurs
    make compare   # vérifie que les cœurs C et Rust calculent exactement les mêmes échantillons
    make m4        # compile les deux cœurs pour le Cortex-M4 (arm-none-eabi-gcc,
                   # cible Rust thumbv7em-none-eabihf)
    make tools     # générateur de flux pour le PC : build/ons-streamgen

Sur la carte, `ons-engine-c -h` (ou `ons-engine-rs -h`, mêmes options) liste les options (périphérique, période, CPU et priorités,
flux, matrice) ; à la fin il affiche les périodes perdues, le temps de traitement d'une
période, la gigue de réveil du thread audio, son temps CPU et l'état de chaque flux reçu.
Sur le PC, `ons-streamgen -d CARTE` envoie les flux et reçoit ceux que la carte renvoie.

## Licence

MIT, voir [COPYING.MIT](COPYING.MIT).
