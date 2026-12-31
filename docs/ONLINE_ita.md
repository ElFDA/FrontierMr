# Gioco online

Due MiSTer giocano insieme allo stesso gioco via internet o in casa. Il netplay
è opera di [misternetplay](https://github.com/vivitheblackmage/misternetplay)
(vivitheblackmage): il suo motore è dentro il `MiSTer` di Frontier, e Frontier
aggiunge le voci per avviarlo. Grazie a quel progetto per tutto questo: la sua
pagina ha la guida completa di ogni sistema, il server e Mesen per il PC.

In Frontier è una novità. Provato finora: SNES, un MiSTer con Mesen su un PC,
ospitando ed entrando. Gli altri sistemi hanno lo stesso motore e non sono ancora
stati provati con Frontier: [segnala](https://github.com/ElFDA/FrontierMr/issues)
quello che non va (ciò che riguarda i core o il server va a misternetplay).

| Sistema | Core netplay | In Frontier |
|---|---|---|
| NES, SNES | `NES_netplay`, `SNES_netplay` | dettagli del gioco, Online rooms |
| Game Boy, Game Boy Color (cavo link) | `GAMEBOY2P_netplay` | dettagli del gioco, Online rooms |
| Game Boy Advance (giochi col Wireless Adapter) | `GBA_netplay` | dettagli del gioco |
| Neo Geo a cartucce (AES) | `NeoGeo_netplay` | dettagli del gioco |
| Bubble Bobble (arcade), ao486 | `jtbubl-netplay`, `ao486_netplay` | dall'OSD del core, vedi la guida di misternetplay |

## Installazione

Frontier contiene il motore, non i core.

1. Prendi `mister-netplay-<versione>.zip` dalle
   [release di misternetplay](https://github.com/vivitheblackmage/misternetplay/releases)
   e copia la cartella `_Netplay`, che sta dentro la sua cartella `SD card`,
   nella radice della SD (`/media/fat`). I core normali restano come sono. Per
   Bubble Bobble copia anche la cartella `_Arcade`, per ao486 segui la sua guida.
2. **Non lanciare il suo script `netplay_on`** e non copiare `MiSTer_online`: è
   un altro programma `MiSTer`, che prenderebbe il posto di Frontier.
3. I due giocatori usano la stessa versione dei core netplay.

## Impostazioni

Frontier Settings -> **Online play**. A su una voce di testo: si scrive con la
tastiera, Invio salva. Finiscono in `/media/fat/netplay.ini`, che si può
modificare anche dal PC.

| Voce | Cos'è | In `netplay.ini` |
|---|---|---|
| Your name | il nome che vedono gli altri, al massimo 12 caratteri | `name=` |
| Server | un netplay-server, `indirizzo` o `indirizzo:porta` | `server=` |
| Server key | la chiave di quel server | `key=` |
| Host address (no server) | l'altro MiSTer, per unirsi direttamente | `peer=` |
| Input delay (frames) | 2-15: 2 in casa, 3-6 via internet; vale quello di chi ospita | `delay=` |
| Direct connection | OFF: sempre attraverso il server | `direct=` |
| New room notices | un messaggio in Frontier quando si apre una stanza | `notify=` |

**Con un server** nessuno apre porte e le stanze aperte si vedono in elenco. Il
server è un programma per Windows, Linux o Raspberry Pi: lo tiene acceso uno di
voi, vedi [misternetplay-server](https://github.com/vivitheblackmage/misternetplay-server).
**Senza server** chi ospita gira la porta UDP 7845 del router al suo MiSTer, e
l'altro giocatore scrive l'indirizzo di chi ospita.

## Con un solo MiSTer

NES e SNES si possono giocare contro un PC (Windows, Linux) con
[mistermesen](https://github.com/vivitheblackmage/mistermesen), Mesen con lo
stesso netplay: **Net Play -> MiSTer netplay...**, stesso server e stessa chiave,
poi Join o Host.

## Giocare

* **Ospitare**: X su un gioco -> **Play online...** -> **Host this game**. Parte
  il core netplay e aspetta l'altro giocatore.
* **Entrare da una stanza**: prima schermata -> **Online rooms** -> A su una
  stanza ("Alex - Contra (NES)"). La voce c'è quando è impostato un server e i
  core netplay sono installati. Serve lo stesso file del gioco nella tua cartella
  dei giochi (con qualunque nome), oppure deve averlo il server: Frontier lo trova
  e lo carica da solo. La prima volta su un sistema legge tutti i suoi giochi, e
  con migliaia di file servono minuti: un file con lo stesso nome di quello di chi
  ospita viene trovato prima, in pochi secondi.
* **Entrare col proprio gioco**: X sul gioco -> Play online... -> **Join a room
  with this game**. È la strada per Neo Geo, GBA e per giocare senza server.
* Un gioco con più versioni ha la riga **Version**: A passa alla successiva. I
  due giocatori devono avere proprio lo stesso file.

"Play online..." compare nei dettagli solo se è installato il core netplay di quel
sistema. I giochi dentro uno zip non si possono giocare online (i romset del Neo
Geo sì).

Prima della sessione Frontier imposta quello che serve al core, senza salvarlo:
RAM Clear sul NES, il Wireless Adapter sul GBA, Console (AES) sul Neo Geo. I
messaggi della sessione compaiono in un riquadro sullo schermo e restano in
`/media/fat/netplay/netplay.log`; li spiega la guida di misternetplay.

L'uscita analogica (CRT) dello SNES può diventare nera per un momento mentre il
gioco aspetta l'altro giocatore: aiuta un input delay più alto.

Un gioco online finisce in Recent come gioco normale, e la modalità Coin-Op non ne
avvia mai uno da sola.

## Satellaview

Con un server che ha la città Satellaview accesa, un gioco BS-X avviato in
`SNES_netplay` mostra quella città. Frontier non ha ancora una voce per questo:
avvia il core da MiSTer -> `_Netplay` -> `_Cores`. Vedi
[misternetplay](https://github.com/vivitheblackmage/misternetplay#the-satellaview-town-snes).
