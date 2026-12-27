# Sega GT Online Recomp · Windows x64

[![Build Windows x64](https://github.com/Andr995/SEGAGTOnline-Recomp/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/Andr995/SEGAGTOnline-Recomp/actions/workflows/ci.yml)

**Sega GT Online per la prima Xbox, ricompilato per Windows a partire dal tuo disco europeo.** Il progetto traduce in C il codice x86 dell'eseguibile Xbox e lo compila per PC. Un runtime Win32 gestisce grafica, audio, comandi, memoria e salvataggi. Puoi usare la resa originale o attivare 16:9, filtri, illuminazione DXR e ricostruzione NVIDIA.

[Scarica lo ZIP Windows x64](https://github.com/Andr995/SEGAGTOnline-Recomp/releases/latest/download/SegaGTOnline-Recomp-Windows-x64.zip) · [Note di rilascio](https://github.com/Andr995/SEGAGTOnline-Recomp/releases/latest) · [Primo avvio](#primo-avvio) · [Trucchi](#trucchi-per-la-carriera) · [Compilazione](#compilazione-da-sorgente) · [Grafica](#grafica-e-prestazioni) · [Salvataggi](#salvataggi-e-aggiornamenti) · [Origini](#da-dove-parte-il-progetto)

> [!IMPORTANT]
> Progetto amatoriale indipendente. Servono una copia personale di **Sega GT Online (Europe)** e gli strumenti indicati sotto. L'EXE contiene il launcher e il runtime. Il codice del gioco viene generato sul tuo PC. Gioco, salvataggi, traduzione e SDK NVIDIA sono esclusi dalla distribuzione. **Xbox Live non è supportato.**

## Primo avvio

**RecompLauncher su Windows x64** · Dalla **v1.1.2** puoi usare [Configurazione facile](#avvio-da-recomplauncher) senza installare Git, Python o un compilatore. Se la v1.1.1 si bloccava dopo l'estrazione della ISO, aggiorna e ripeti la preparazione.

### 1. Verifica la tua edizione

| Dato | Edizione supportata |
| --- | --- |
| Sistema e regione | Xbox originale · PAL Europa |
| Title ID | `0x53450021` |
| XDK | `1.0.5659` |
| Impronta SHA-256 di `default.xbe` | `3a08fb1d84373e803cca4d762e36729d96149203418b4e9e9796d62580bc46cf` |

Il controllo riguarda **il file dentro il disco**, quindi l'impronta dell'intera ISO sarà diversa. Se hai già estratto il disco puoi controllare il file in PowerShell.

```powershell
Get-FileHash "D:\Giochi\Sega GT Online (Europe)\default.xbe" -Algorithm SHA256
```

### 2. Prepara Windows

Usa Windows 10 o 11 a 64 bit con una GPU Direct3D 11. **Per la versione autonoma con Play.bat e per la compilazione da sorgente** installa [Git per Windows](https://git-scm.com/download/win), [Python 3](https://www.python.org/downloads/windows/) con `pip` e `venv` (consigliato 3.11–3.13) e [GCC MinGW-w64 x64](https://www.msys2.org/). Con MSYS2 puoi installare `mingw-w64-ucrt-x86_64-gcc` dal terminale UCRT64 e aggiungere `C:\msys64\ucrt64\bin` al PATH di Windows.

Apri una **nuova** finestra PowerShell. I tre comandi devono funzionare e l'ultimo deve stampare `x86_64-w64-mingw32`.

```powershell
git --version
python --version
gcc -dumpmachine
```

Al primo avvio serve accesso a Internet per recuperare Capstone e le firme OOVPA se mancano. Il gioco viene letto dal disco locale.

### 3. Estrai e avvia

1. Apri [l'ultima release](https://github.com/Andr995/SEGAGTOnline-Recomp/releases/latest) e scarica **SegaGTOnline-Recomp-Windows-x64.zip** dalla sezione **Assets**. Gli archivi **Source code** servono per [compilare dai sorgenti](#compilazione-da-sorgente).
2. Estrai **tutto** lo ZIP in una cartella scrivibile, per esempio `C:\Giochi\SGT`. Mantieni insieme `build`, `runtime`, `scripts` e `tools`. Spostando il solo EXE si perdono gli strumenti per la prima traduzione.
3. Apri **`Play.bat`**. Seleziona la tua ISO Xbox compatibile o la cartella completa che contiene `default.xbe`. Per il rilevamento automatico puoi mettere `Sega GT Online (Europe)` accanto a `Play.bat`. Mantieni l'intera struttura del disco, inclusi `Media`, `adx`, `afs`, `aix` e `movie`.
4. Attendi la fine dell'analisi e della compilazione. Il primo avvio può richiedere diversi minuti. I successivi riutilizzano `lifted.dll`. Se il launcher è nascosto, tieni premuto **Alt** durante l'avvio.
5. Seleziona **1080p** e **16:9**. Per iniziare prova Direct3D 11 e FXAA. Alla schermata iniziale usa **Start** sul controller o **Maiusc + Invio**.

### Avvio da RecompLauncher

1. In **Setup** scegli una ISO/XISO Xbox non compressa del disco europeo originale oppure la cartella estratta completa. Se l'immagine non viene riconosciuta, scegli la cartella che contiene `default.xbe` e `Media`. Un eseguibile PAL modificato può avere un'impronta diversa da quella supportata.
2. Consenti il download degli strumenti portatili. La preparazione verifica le impronte SHA-256 prima dell'estrazione e usa una cartella privata in `recompdata/cache/sdk1`. Scarica Python, Capstone e XbSymbolDatabase. Se nel PATH manca GCC MinGW-w64 x64, scarica anche LLVM-MinGW. Servono fino a 205 MB di download e si consigliano 6 GB liberi per l'estrazione e la compilazione. Non servono privilegi di amministratore.
3. Attendi la fine della compilazione. Possono servire diversi minuti. Mantieni disponibile la copia selezionata. Se la preparazione fallisce, apri `setup.log` nella cartella dati di RecompLauncher. Per errori prima dell'avvio controlla anche `launch.log`. Se segnali il problema, indica l'ultima fase e l'errore oscurando i percorsi personali. Non allegare file del gioco.

**Play** avvia direttamente il gioco. Tieni premuto **Alt** all'avvio per aprire il launcher interno e configurare grafica, comandi e trucchi. RecompLauncher usa un profilo separato in `RECOMPLAUNCHER_DATA`, con le cartelle `save` e `save-cheats`. I salvataggi della versione autonoma restano al loro posto e non vengono importati automaticamente.

## Da dove parte il progetto

Il punto di partenza è [**SpartanRecomp-Win- di Andr995**](https://github.com/Andr995/SpartanRecomp-Win-), port Windows di [**spartan-total-warrior-recomp di ze-castro**](https://github.com/ze-castro/spartan-total-warrior-recomp). Il progetto originale per macOS ha fornito il sistema di analisi dell'eseguibile Xbox, il traduttore x86 → C e le implementazioni dei servizi Xbox. Il port Windows ha portato questa base su Win32, Direct3D 11 e XInput.

Questo adattamento usa l'eseguibile, le librerie e il comportamento grafico della versione europea di Sega GT Online come riferimento. Il prefisso `STW_`, il nome `libstw.dll.a` e i file Metal rimasti nel repository testimoniano la provenienza del codice. Il target verificato qui è **Windows x64**. I documenti contrassegnati come archivio descrivono il progetto originario.

### Come arriva il codice dal disco alla CPU

```text
default.xbe PAL
    ├─ discover.py       individua funzioni e flusso di controllo
    ├─ oovpa_match.py    riconosce le funzioni delle librerie Xbox
    └─ lift.py           traduce le istruzioni x86 in C
          │
          ├─ gen_libstubs.py + gen_kernel.py   collegano le chiamate Xbox
          └─ compile_lifted.py + GCC           compilano il codice in blocchi
                         │
                     lifted.dll  ← creata localmente
                         │
              SegaGTOnlineRecomp.exe
                  ├─ Win32 e XInput
                  ├─ WinMM
                  └─ Direct3D 11 / D3D11On12 + DXR opzionale
```

La **ricompilazione statica** avviene prima dell'esecuzione delle funzioni di gioco. Separare la DLL tradotta dal runtime permette di distribuire l'EXE senza includere la traduzione del disco. Il launcher controlla l'impronta di `default.xbe` e usa [build_id.txt](build_id.txt) per distinguere le versioni della cache.

### Interventi specifici per Sega GT Online

| Area | Modifiche e motivo |
| --- | --- |
| Avvio e menu | Riconoscimento delle tabelle di salto e dei limiti degli indici nel [traduttore](tools/lift.py). Evita di leggere dati come istruzioni e recupera anche una funzione di gara adiacente a una tabella. [Test di regressione](tools/test_switches.py) per il blocco dopo il titolo. |
| Chiamate Xbox | [Mappatura XDK 5659](runtime/data/libnames.txt), gestione delle chiamate a kernel, XAPI, DirectSound e grafica NV2A. La compilazione a blocchi riduce la memoria richiesta da GCC. |
| Auto e pista | Conversione degli shader in HLSL, gestione delle superfici dei riflessi e del retrovisore, riflessi della carrozzeria e luci sui bordi dei pannelli. |
| Proporzioni e HUD | La camera PAL produce già la prospettiva 16:9. Il renderer evita una seconda correzione orizzontale. Menu e filmati mantengono il 4:3. HUD al 78% e filtro Catmull-Rom su scritte, icone e comandi. La risoluzione delle texture di partenza resta un limite. |
| Audio | Mixer stereo WinMM a 48 kHz, gestione di volume, pitch e loop DirectSound, interpolazione cubica, ricampionamento della musica e limitatore per ridurre distorsione e crepitii. |
| Fluidità | Sincronizzazione a 60 Hz e contatore dei fotogrammi prodotti dal gioco. Le ripresentazioni dello stesso fotogramma non aumentano la lettura di F3. |
| Profilo | Identità della console associata all'utente Windows e salvataggi persistenti. La compilazione si ferma se l'EXE di destinazione è aperto, così puoi salvare prima di chiuderlo. |

## Trucchi per la carriera

Tieni premuto **Alt** all'avvio se il launcher è nascosto. Apri **Trucchi**, scegli le opzioni e premi **Play**. Le opzioni si azzerano alla chiusura del gioco.

| Opzione | Effetto |
| --- | --- |
| Saldo minimo | La carriera dispone di almeno 100.000, 1.000.000 o 9.999.999 crediti. Un saldo superiore resta disponibile. La schermata di caricamento può ancora mostrare il valore registrato nel salvataggio. |
| Acquisti gratuiti | Impedisce gli addebiti sul saldo della carriera e mantiene gli accrediti. Il negozio verifica il prezzo prima di confermare. Per acquistare un'auto costosa puoi attivare anche il saldo minimo. |
| Disattiva tutti i trucchi | Azzera entrambe le selezioni prima di avviare il gioco. |

Al primo avvio con almeno un trucco, il launcher copia **tutto** il profilo di salvataggio in `save-cheats` accanto a `save`. In seguito le due carriere avanzano separatamente. Per riprendere la copia scegli almeno un trucco a ogni avvio. Per tornare ai progressi originali avvia con entrambe le opzioni disattivate. Il launcher interrompe l'avvio se non riesce a preparare la copia.

## Grafica e prestazioni

Apri **More filters… → Graphics filters**. Il preset **Original** ripristina la resa di base. **Performance**, **Balanced** e **Ultra** regolano filtri, illuminazione e campionamento. Puoi intervenire separatamente su FXAA, MSAA, filtro anisotropico, nitidezza, colore, bloom, ombre di contatto, riflessi e vernice.

| Opzione | Che cosa fa |
| --- | --- |
| Direct3D 11 | Percorso predefinito. Buon punto di partenza per provare le gare con più auto. |
| DirectX 12 (D3D11On12) | Esegue la parte D3D11 sul dispositivo D3D12 tramite il livello di interoperabilità di Windows. Si applica all'avvio. `Play DX12.bat` lo abilita per una sessione. Se la creazione del dispositivo fallisce il runtime tenta D3D11. |
| Ray tracing + GI (DXR) | Richiede DXR 1.1. Usa raggi hardware per ombre, riflessi e un rimbalzo di luce indiretta. Il buffer di illuminazione da 512 × 288 viene filtrato con la profondità della scena. Disponibile con entrambi i percorsi grafici. |
| Hybrid path tracing (DXR) | Aggiunge trasporto indiretto dopo impatti diffusi o lucidi. Low e Medium arrivano a due impatti secondari, High a tre. Funziona anche senza DLSS. |
| DLSS Quality | Con il [modulo NVIDIA](#modulo-nvidia-opzionale), ricostruisce la vista principale da 720p in su. HUD, menu e specchietto sono composti separatamente. |
| DLSS + Ray Reconstruction | Attiva DXR e DirectX 12. Il modello di ricostruzione dei raggi usa la coda D3D12 nativa. Su D3D11 viene usato DLSS Super Resolution. |
| DLSS Performance + RR | Riduce a metà larghezza e altezza interne della vista principale prima della ricostruzione. Può alleggerire il lavoro della GPU a scapito dei dettagli fini. |

Il rendering è **ibrido**. La scena di base usa la rasterizzazione. Il tracciamento dei raggi vede i triangoli opachi inviati dal gioco nel fotogramma corrente. Le parti trasparenti e gli oggetti scartati prima del disegno possono mancare nei riflessi. Cielo, materiali e movimenti di alcune mesh sono approssimati. Su bordi delle auto e superfici riflettenti possono ancora comparire sfarfallii o brevi scie.

### Riferimento a 1080p

Prove locali con **RTX 3060 Ti**, Quick Battle, Iron City Circuit, Mustang GT, FXAA, campionamento Low e path tracing ibrido attivo. Medie su un tratto di 1.631 fotogrammi in due corse con input programmati.

| Configurazione | FPS medi |
| --- | ---: |
| Direct3D 11 + DLSS Quality | 59,0 |
| DirectX 12 + DLSS Performance + Ray Reconstruction | 52,2 |

Sono due configurazioni complete e il confronto non isola il costo di un singolo effetto. Per puntare ai 60 FPS prova prima Low e FXAA, poi disabilita il path tracing se necessario. Con **F11** puoi misurare la differenza con e senza DXR. Pista, numero di auto, CPU e GPU influiscono sul risultato.

## Comandi

È supportato un controller XInput. La tastiera passa automaticamente tra menu e guida. La tabella assume la configurazione originale dei pulsanti.

| Tasti | Azione |
| --- | --- |
| Maiusc + Invio | Start |
| Frecce | Navigazione nei menu |
| Invio | Conferma / acceleratore |
| W / S | Acceleratore / freno |
| A / D | Sterzo progressivo |
| Maiusc | Limita lo sterzo mentre lo tieni premuto |
| E / Spazio | Freno / retromarcia da fermo |
| Maiusc + clic sinistro | Freno a mano |
| Esc | Pausa / indietro |
| F3 / F10 | Contatore FPS / schermo intero |
| F4 / F5 | Cambia profilo colore / sospende temporaneamente effetti e post-processing |
| F6 / F7 / F8 | Anti-aliasing / nitidezza / filtro anisotropico |
| F11 | Attiva o disattiva DXR e salva la scelta |

## Salvataggi e aggiornamenti

Con `Play.bat` il profilo predefinito si trova in `%APPDATA%\Sega GT Online Recomp`. Incolla il percorso in Esplora file. Se usi `STW_HOME` o una configurazione portatile con `save` nella cartella di lavoro, controlla quella posizione.

- **`save\`** contiene i progressi. Chiudi il gioco e copia tutta la cartella per il backup, incluso **`console.dat`**. L'identità usa la protezione dell'account Windows. Il ripristino su un altro account o PC può non funzionare.
- **`stw_settings.txt`** contiene le preferenze. **`stw.log`** può aiutare nella diagnosi.
- **`lifted\`** contiene la traduzione locale. **`work\`** contiene file di preparazione temporanei. Mantienili privati come il disco.

Per aggiornare, estrai lo ZIP in una nuova cartella e seleziona di nuovo la tua copia. Mantieni il profilo e il backup. Se hai una vecchia installazione e compare *Unable to load title*, esegui il backup **prima** di confermare una reinizializzazione. Verifica anche l'eventuale copia `save\sgt2002x.pre-identity.bak`.

## Compilazione da sorgente

Dopo aver installato i [prerequisiti](#2-prepara-windows), esegui in PowerShell.

```powershell
git clone https://github.com/Andr995/SEGAGTOnline-Recomp.git
cd SEGAGTOnline-Recomp
.\build.bat
.\Play.bat
```

`build.bat` richiama [build.ps1](build.ps1). Produce **`build\SegaGTOnlineRecomp.exe`** e **`build\libstw.dll.a`**. La libreria di importazione serve per collegare `lifted.dll` al runtime. Puoi anche aprire direttamente `Play.bat` dopo il clone per compilare l'EXE se manca.

Per creare lo ZIP Windows dagli stessi file usati da [GitHub Actions](https://github.com/Andr995/SEGAGTOnline-Recomp/blob/main/.github/workflows/ci.yml), esegui questo comando nel clone Git.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\package-windows.ps1 -Zip
```

Lo script usa i file **nell'indice Git**, li esporta in una cartella nuova sotto `build\package-…`, compila il runtime e stampa il percorso dello ZIP. Le modifiche locali non aggiunte all'indice restano fuori. Non archiviare l'intera cartella `build`, che può contenere dati generati dal tuo disco.

### Modulo NVIDIA opzionale

Per DLSS e Ray Reconstruction servono una GPU RTX supportata, driver compatibili, Visual Studio 2022 con **Sviluppo di applicazioni desktop con C++** e Windows SDK. Consulta la [licenza NVIDIA](https://github.com/NVIDIA/DLSS/blob/9981c6350dc58c0ce21f024fd65e31e851c31689/LICENSE.txt). Dalla radice del progetto in una **Developer PowerShell x64** con `cl.exe` disponibile, esegui una volta questi comandi.

```powershell
git clone https://github.com/NVIDIA/DLSS.git build\DLSS
git -C build\DLSS checkout 9981c6350dc58c0ce21f024fd65e31e851c31689
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\build-ngx.ps1 -Sdk build\DLSS
```

Lo script verifica le firme NVIDIA e affianca `stw_ngx.dll`, `nvngx_dlss.dll`, `nvngx_dlssd.dll` e la licenza all'EXE. Riavvia il launcher, scegli una modalità NVIDIA e usa **F3** in finestra per verificare il modello attivo. Per i dettagli tecnici vedi [diagnostica](docs/DEBUGGING.md).

### Sviluppo e test

La CI verifica la sintassi Python, i comandi Windows, il saldo, la separazione dei salvataggi e la compilazione del pacchetto senza disco. Per ripetere il test della tastiera dopo la build usa i comandi seguenti.

```powershell
gcc -O2 -Iruntime tools/test_input_win32.c runtime/input_win32.c -o build/test_input.exe
.\build\test_input.exe
```

Per analizzare il tuo eseguibile PAL e ripetere i test sulle tabelle di salto puoi usare la procedura di sviluppo. Usa un clone separato se hai già una cartella `game`, perché la preparazione riutilizza quella esistente.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\prepare.ps1 "D:\Giochi\Sega GT Online (Europe)"
.\.venv\Scripts\python.exe tools\test_switches.py
```

Il test Windows della carriera crea un profilo temporaneo. Con la DLL locale indicata sotto esegue anche la chiamata indiretta `0x99744 → 0xC0FC0` con un evento di prova e controlla accrediti e addebiti attraverso il codice tradotto. Senza `STW_LIFTED` esegue solo i test del runtime.

```powershell
.\build.bat -TestCareer
$env:STW_LIFTED = "$env:APPDATA\Sega GT Online Recomp\lifted\3a08fb1d-career-v4\lifted.dll"
.\build\career-test\SegaGTOnlineRecomp.exe
Remove-Item Env:STW_LIFTED
```

Dopo la preparazione, `.\build.bat -Static` collega il codice tradotto direttamente nell'EXE. **Questa variante è esclusivamente locale.** Per tornare alla build distribuibile esegui `.\build.bat` senza opzioni. Consulta anche [widescreen e HUD](docs/WIDESCREEN.md) e [diagnostica](docs/DEBUGGING.md).

## Stato delle prove e problemi comuni

La cache `career-v4` include la funzione di carriera che mancava dopo una tabella di salto. Il runtime ora campiona tutte le sei facce delle mappe di riflessione RGB565 da 64 e 128 pixel. Il primo avvio dopo l'aggiornamento rigenera la traduzione se manca la nuova DLL.

Sono stati provati l'ingresso in Quick Battle, frenata, pausa e riavvio a Iron City Circuit. In carriera sono stati verificati acquisto di una Celica 1600 GT, salvataggio, caricamento dopo il riavvio, montaggio di un componente e ingresso a Speed Ring 2002. È stato osservato anche il replay. Rimangono da verificare completamento della gara, risultati, carriera completa e tutte le piste.

| Sintomo | Controllo consigliato |
| --- | --- |
| Eseguibile Xbox rifiutato | Verifica l'impronta di `default.xbe` e la presenza di tutti i file del disco europeo. |
| La preparazione si interrompe | Prova i tre comandi dei prerequisiti in una nuova shell. Verifica che Git raggiunga GitHub, che Python possa installare Capstone e che la cartella sia scrivibile. |
| Manca `libstw.dll.a` | Estrai nuovamente lo ZIP completo oppure ricompila con `build.bat`. |
| Non vedi le impostazioni | Tieni premuto Alt all'avvio. DirectX 12 richiede un riavvio. |
| Riflessi anomali o scie | Confronta la stessa inquadratura con F11 e F5. Per una segnalazione indica auto, pista, telecamera, GPU, driver e modalità grafica. |
| HUD troppo grande | Prova `$env:STW_HUD_SCALE = "0.70"` in PowerShell e avvia `.\Play.bat` dalla stessa finestra. L'intervallo è 0,60–1,00. |

## Crediti e licenze

Grazie a [ze-castro](https://github.com/ze-castro/spartan-total-warrior-recomp) per il progetto di ricompilazione originale e ad [Andr995](https://github.com/Andr995/SpartanRecomp-Win-) per la base Windows. Il riconoscimento delle librerie usa [XbSymbolDatabase di Cxbx-Reloaded](https://github.com/Cxbx-Reloaded/XbSymbolDatabase). Il progetto usa anche Capstone, la tabella delle esportazioni di nxdk e dichiarazioni Direct3D di MinGW-w64.

Il codice del progetto segue la [licenza del repository](LICENSE). Le dipendenze conservano le [rispettive licenze](THIRD_PARTY.md). Sega GT Online, i marchi e i contenuti originali appartengono ai rispettivi titolari. Non inviare immagini disco, asset, salvataggi, codice tradotto o build statiche nelle issue e nelle pull request.
