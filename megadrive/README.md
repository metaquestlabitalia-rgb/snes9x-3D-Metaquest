# Mega Drive 3D per Meta Quest

Emulatore Mega Drive / Genesis per Meta Quest con la stessa idea di Snes9x 3D:
il gioco sta su uno schermo curvo davanti a te, e i suoi livelli grafici sono
messi a profondità diverse, così il fondale sta dietro, il livello di gioco in
mezzo e i personaggi davanti.

Usa il core [Genesis Plus GX](https://github.com/ekeeke/Genesis-Plus-GX) e il
frontend VR di Snes9x 3D (schermo, menu, controller, gamepad).

## Come funzionano gli strati

Il chip video del Mega Drive (VDP) disegna ogni riga mettendo insieme quattro
cose: il **Piano B** (di solito il fondale), il **Piano A** (di solito il
livello), la **Window** (barre di stato e punteggi, quando il gioco la usa) e
gli **sprite** (personaggi, nemici, oggetti). Ogni tile e ogni sprite ha anche
un bit di priorità alta/bassa.

`gpgx-vr-layers.patch` modifica il renderer di Genesis Plus GX per tenere una
copia di ciascuno di questi pezzi prima che vengano fusi. Il frontend li riceve
separati e li sposta in profondità ognuno per conto suo:

- Piano B: il più lontano
- Piano A: in mezzo
- Sprite: davanti
- Window: sul piano dello schermo, come un HUD

Dentro ogni pixel l'ordine resta quello del Mega Drive vero (sprite alta
priorità > A alta > B alta > sprite bassa > A bassa > B bassa > sfondo), quindi
l'immagine composta è identica a quella dell'emulatore normale. È verificato
pixel per pixel, anche in modalità shadow/highlight.

Nel menu, **Depth mode** passa da `Layers` (strati separati) a `Warp`
(immagine unica deformata in base alla priorità).

## Filtri (Settings)

Tutti spenti all'inizio, si accendono e spengono dal menu:

- **Line parallax → on** (acceso di default): i giochi Mega Drive fanno la
  parallasse facendo scorrere fasce di righe a velocità diverse dentro lo
  stesso piano, per esempio nuvole lente, colline più veloci e prato veloce
  come la telecamera. L'emulatore misura quanto scorre ogni riga rispetto al
  Piano A e mette ogni fascia alla profondità che quella velocità indica:
  ferma vuol dire in fondo, alla stessa velocità vuol dire alla profondità del
  livello. Si può misurare solo quando lo scenario si muove, quindi le fasce
  prendono la loro profondità dopo i primi passi e da lì la tengono.
- **Sprite volume → Low / Medium / High**: dà volume ai personaggi. Ogni
  sprite si "gonfia" verso di te, di più al centro e per niente sul contorno,
  come un cuscino; con High il centro esce di quasi un metro. Guardato di fronte resta identico pixel per pixel: cambia
  solo la profondità.
- **Pixel art filter → xBR**: arrotonda le scalette della pixel art. Lavora su
  ogni strato da solo, una volta per fotogramma del gioco (a 3x), così i
  contorni dei personaggi diventano lisci contro il vuoto e non si portano
  dietro pezzi dello sfondo quando gli strati si separano.
- **Screen effect → Scanlines / CRT**: le righe del televisore, e con CRT anche
  la griglia dei fosfori. Stanno sul vetro dello schermo, non sugli strati, e
  si attenuano da sole quando sarebbero troppo fini per il visore.
- **Depth blur → Light / Strong**: sfoca gli strati lontani più di quelli
  vicini, come una messa a fuoco. Gli sprite (lo strato più avanti) e la
  Window restano sempre nitidi.

- **Edge fade → 3% … 22%**: i bordi dello schermo si dissolvono dolcemente
  in quello che c'è intorno, invece di finire netti. Il numero è quanto è larga
  la sfumatura rispetto alla larghezza dello schermo. Con valori alti si
  sfuma anche la parte alta, dove molti giochi tengono punteggio e vite.
- **Room around → on**: intorno allo schermo vedi la tua stanza, attraverso le
  telecamere del visore (passthrough del Quest). Va benissimo insieme a Edge
  fade: il gioco si dissolve nella stanza. Su visori che non lo supportano la
  voce dice *not available*.

Gli stessi filtri e opzioni ci sono anche in Snes9x 3D.

I giochi Master System e Game Gear partono, ma restano piatti: usano un'altra
modalità video che lo split non gestisce.

## Menu e schermo con i controller

Il menu si apre a destra dello schermo, girato verso di te, così mentre cambi
le impostazioni vedi il gioco. Con il menu aperto e i controller Touch in mano:

- **punta il menu e stringi il grip** (il tasto laterale): il menu ti segue
  finché tieni stretto, e resta dove lo lasci;
- **punta altrove e stringi il grip**: prendi lo schermo e lo sposti o lo giri;
- **stringi tutti e due i grip** sullo schermo: lo sposti con le due mani e,
  allargando o avvicinando le mani, lo ingrandisci o rimpicciolisci.

*Recenter screen* rimette schermo e menu davanti a te.

## Comandi

Gamepad (Xbox e simili), disposizione classica a 6 tasti:

| Xbox | Mega Drive |
|---|---|
| X / A / B | A / B / C |
| Y | Y |
| LB / RB | X / Z |
| Start / View | Start / Mode |
| Croce, stick sinistro | Croce |
| LT tenuto premuto | Salva nello slot scelto nel menu |
| RT tenuto premuto | Carica dallo slot scelto nel menu |
| Tasto Xbox, click stick destro, View+Start | Menu opzioni |

Per salvare o caricare basta tenere premuto il grilletto per poco più di
mezzo secondo; un avviso davanti allo schermo conferma com'è andata.

Controller Touch: X sinistro = A, A destro = B, B destro = C, Y sinistro = Y,
grilletti = X e Z, grip sinistro = Mode, grip destro = Start, stick sinistro =
croce, tasto menu sinistro = menu opzioni. Tutto si può cambiare da
*Controls...*.

## ROM

Formati: `.md .bin .gen .smd .sms .gg .sg .zip`. Si mettono in
`/sdcard/Android/data/com.megadrive3d.vr/files/roms/`, oppure si sceglie
un'altra cartella dal menu (*Settings → ROM folder*, dopo aver dato l'accesso
ai file).

Salvataggi della batteria in `files/saves/`, stati in `files/states/`. BIOS e
lock-on opzionali (`bios_MD.bin`, `sk.bin`, ...) in `files/system/`.

## Compilare

Su GitHub la compilazione parte da sola a ogni modifica di questa cartella
(workflow *Mega Drive 3D APK*); l'APK è nell'artefatto `megadrive-3d`.

In locale servono Android SDK con NDK, CMake e build-tools:

    bash megadrive/build.sh build

Lo script scarica Genesis Plus GX al commit fissato in `build.sh`, applica la
patch e compila. L'app ha un pacchetto suo (`com.megadrive3d.vr`), quindi si
installa accanto a Snes9x 3D.

## Licenza

Genesis Plus GX è © Charles MacDonald, Eke-Eke e altri, distribuito con una
licenza **non commerciale**: questo programma e le sue versioni modificate non
possono essere vendute né usate in attività commerciali, e chi le distribuisce
deve includere il sorgente completo. Il testo integrale è nel `LICENSE.txt` di
Genesis Plus GX. Le modifiche al core sono tutte in `gpgx-vr-layers.patch`; la
colla in `cpp/gpgx/` viene dal port SDL di Genesis Plus GX. Il frontend viene
da Snes9x 3D, a sua volta sotto la licenza non commerciale di Snes9x.
