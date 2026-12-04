# Sega Rally 2 Native per macOS (Apple Silicon)

*English: [README-macOS.md](README-macOS.md)*

Port non ufficiale per macOS di [Sega Rally 2 Native](https://github.com/snicolast/SegaRally2Native). Non è un emulatore: il programma originale del cabinato viene ricompilato **sul tuo Mac** partendo dalla **tua copia** del gioco e disegnato con un renderer Vulkan moderno (con l'upscaling MetalFX sulle GPU Apple).

> **La ROM non è inclusa, né lo sarà mai.** In questo repository non c'è nessuna ROM, nessun codice del gioco, niente musica e niente voci. Ti serve la tua copia del gioco arcade, `srally2.zip`: il gioco viene costruito da quella, sul tuo Mac.
>
> **Niente download pronti.** La [LICENSE](LICENSE) non permette a nessuno di condividere una versione compilata, perché contiene il gioco ricompilato dalla ROM. Ognuno se la compila da sé. Non condividere la tua `SegaRally2.app`: dentro c'è la tua ROM.

## Cosa serve

- Un Mac con Apple Silicon (M1 o successivi) e un macOS recente.
- La tua **`srally2.zip`**, il set ROM arcade di Sega Rally 2 (nome MAME). Non estrarla.
- Circa 3 GB di spazio libero.

## 1. Installa gli strumenti (una volta sola)

Apri il **Terminale** e incolla questi blocchi uno alla volta.

Strumenti da riga di comando di Xcode (si apre una finestra da confermare):

```
xcode-select --install
```

[Homebrew](https://brew.sh), se non lo hai già:

```
/bin/bash -c "$(curl -fsSL https://raw.githubusercontent.com/Homebrew/install/HEAD/install.sh)"
```

CMake, Ninja e Python:

```
brew install cmake ninja python git
```

Il **Vulkan SDK per macOS** di LunarG: scaricalo da <https://vulkan.lunarg.com/sdk/home#mac> e installalo nella posizione predefinita (`~/VulkanSDK`). La compilazione lo trova da sola.

## 2. Scarica il sorgente

```
cd ~
git clone -b macos-port https://github.com/bonna79/SegaRally2Native.git
```

In alternativa scarica lo zip del sorgente da una [release](https://github.com/bonna79/SegaRally2Native/releases) ed estrailo nella tua cartella home come `SegaRally2Native`.

## 3. Dove mettere la ROM

Copia la tua **`srally2.zip`** (ancora compressa) nella cartella `SegaRally2Native`, accanto a `build.sh`:

```
SegaRally2Native/
├── build.sh
├── srally2.zip      ← la tua ROM va qui
├── src/
└── ...
```

Puoi anche tenerla altrove e indicarne il percorso: `./build.sh ~/roms/srally2.zip`.

La prima compilazione estrae dallo zip quello che serve nella cartella `data/`. Per le compilazioni successive lo zip non serve più.

## 4. Compila

```
cd ~/SegaRally2Native
./build.sh
```

La prima volta scarica le librerie e ricompila il gioco: qualche minuto. Alla fine scrive `Done: ./SegaRally2 (macOS / Linux port …)`.

## 5. Gioca

```
open SegaRally2.app
```

Oppure fai doppio clic su **SegaRally2.app** nel Finder. Puoi trascinarla nel Dock o copiarla in **Applicazioni**: è autonoma. La prima volta macOS potrebbe bloccarla perché non è firmata. In quel caso fai clic destro sull'app, scegli **Apri** e poi di nuovo **Apri**.

Impostazioni, record e salvataggi stanno in `~/Library/Application Support/SegaRally2Native`.

## Aggiornare a una nuova versione

```
cd ~/SegaRally2Native
git checkout macos-port
git pull
./build.sh
```

Le tue impostazioni restano come sono.

## Impostazioni per Mac nel menu

In **SETTINGS > DISPLAY**:

- **UPSCALER**: OFF, METALFX SPATIAL (predefinito) o METALFX TEMPORAL.
- **UPSCALER QUALITY**: PERFORMANCE 67%, BALANCED 75% (predefinito), QUALITY 85% oppure NATIVE 100%. NATIVE c'è solo con TEMPORAL: è il più nitido e il più pesante, per i Mac più potenti. Quando la GPU è troppo carica, la risoluzione scende da sola per un attimo.
- Queste due opzioni valgono dopo un riavvio, che il gioco propone quando esci dalle impostazioni.

In **PICTURE**, **SHARPEN** può essere OFF, LOW, MEDIUM (predefinito) o HIGH. HIGH è adatto a METALFX TEMPORAL.

Schermo intero: fn+F11 oppure Option+Invio. Aprendo l'app dal Finder si attiva anche la Modalità Gioco di macOS.

## Problemi

- **"ROM not found"**: `srally2.zip` non è accanto a `build.sh`. Spostala lì o passa il percorso a `./build.sh`.
- **Errori "Vulkan" in compilazione o all'avvio**: installa il Vulkan SDK di LunarG in `~/VulkanSDK` e rilancia `./build.sh`.
- **Registro del gioco**: `~/Library/Application Support/SegaRally2Native/run.log`. I secondi con frame saltati finiscono in `out/slow.log` nella stessa cartella.

## Ringraziamenti

Un grande grazie a **[snicolast](https://github.com/snicolast)** per l'enorme lavoro su **[Sega Rally 2 Native](https://github.com/snicolast/SegaRally2Native)**: il gioco ricompilato, il renderer Vulkan, i menu e tutto ciò su cui si basa questo port. Questo port aggiunge solo la parte Mac; tutto il merito del gioco va al progetto originale.

Sega Rally 2 è un marchio di SEGA. Questo è un progetto amatoriale, non affiliato né approvato da SEGA.
