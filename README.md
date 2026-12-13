# kyl4conv-win

Porting nativo per Windows di `kyl4conv` (da [MastaG/KytyPS5-Native](https://github.com/MastaG/KytyPS5-Native), PR #9 / branch `bc250`) per creare e verificare archivi **KYL4** (`.lz4.zar`, formato ZArchive con blocchi LZ4-HC) direttamente su Windows: senza WSL, senza dipendenze DLL esterne.

## Formati di input supportati (`kyl4conv.exe`)

Il formato dell'input viene rilevato automaticamente (cartella vs file, firma del filesystem per le immagini):

| Input | Rilevamento | Descrizione |
|---|---|---|
| Cartella di gioco | è una directory | Dump di una cartella → KYL4 in un solo passaggio multi-thread. I symlink vengono ignorati; le voci non accessibili vengono saltate con un avviso. |
| `.zar` (ZArchive zstd) | footer `ZAR1`, versione 1 | Conversione zstd → KYL4. Le sezioni di metadati (nomi, albero dei file, directory/meta) vengono copiate invariate. Un `.zar` già KYL4 viene rifiutato. |
| Immagine `.exfat` | identificatore `"EXFAT   "` a offset 3 | Filesystem exFAT: ogni file viene letto a blocchi dalla chain di cluster dell'immagine e streammato direttamente nel pipeline KYL4. |
| Immagine `.ffpfsc` | magic PFS `20130315` a offset 8 | Immagine PFS non firmata il cui payload è un container PFSC (compressione zlib per blocchi da 64 KiB, decodificato on-demand via miniz). Il filesystem interno **deve essere exFAT** (altri payload interni non sono ancora supportati). |
| Immagine `.ffpkg` | magic superblock UFS2 `0x19540119` | Filesystem UFS2 (Fast File System) con dump di gioco; i file sono letti through l'albero di puntatori FFS on-demand. |
| `.pkg` (debug package PS5) | magic FIH/LIH a offset 0 | **Conversione diretta** (vedi sotto): PFS esterna → immagine interna NAPS+Kraken → file di gioco through il pipeline KYL4. I package metadata-only vengono ispezionati, non convertiti. |

Tutti i formati immagine e cartella vengono streammati direttamente verso il `.lz4.zar` finale: **nessun file temporaneo**, nessuna estrazione intermedia (blocchi compressi/decompressi on-demand, batches da 128 MiB prefetchati da un thread reader dedicato).

## Uso

```
kyl4conv.exe <in.zar | in.exfat | in.ffpfsc | in.ffpkg | .pkg | cartella> [out.lz4.zar] [hc_level=N] [threads=N|auto] [--no-verify] [--tui]
```

- **Drag & drop:** trascina direttamente una cartella di gioco, un `.zar`, un'immagine `.exfat`/`.ffpfsc`/`.ffpkg` sopra `kyl4conv.exe` (aprirà una console e manterrà la finestra aperta alla fine con "Press Enter to exit").
- **Opzioni** (riconosciute in qualsiasi posizione nella riga di comando):

| Opzione | Descrizione |
|---|---|
| `hc_level=N` | Livello compressione LZ4-HC (`2..12`, default `6`; più alto = rapporto migliore, più lento). Fuori range = errore. |
| `threads=N\|auto` | Thread di compressione (default: tutti i thread hardware della CPU; `auto`/`default` equivale al default). |
| `--no-verify` | Salta la verifica di integrità SHA-256 dell'input e i round-trip di verifica per blocco (più veloce, meno sicuro). |
| `--no-space-check` | Salta il controllo pre-conversione dello spazio libero (vedi sotto). |
| `--tui` | Due modalità: **senza argomenti** avvia l'applicazione TUI interattiva (browser file → opzioni → conversione → risultati); **con un input** mostra la dashboard di avanzamento a schermo intero invece della barra a riga singola. In entrambi i casi è inattiva se l'output non è una console (piping/redirect invariati). |
| `--help`, `-h`, `/?` | Mostra l'uso. |

### Controlli pre-conversione (spazio e dimensione)

Prima di ogni conversione il tool misura la dimensione raw dell'input (scan ricorsivo per le cartelle, O(1) per i file), stima la dimensione dell'archivio compresso e la confronta con lo spazio libero sul volume di output:

- **Stima realistica**: i dati di gioco tipicamente compressano a ~40-60% con LZ4-HC, ma i blocchi incomprimibili restano ~1:1. La stima usa un rapporto prudenziale di 0.75x più un overhead fisso per la struttura dell'archivio (offset records, name table, tree, footer).
- **Abort se lo spazio è chiaramente insufficiente**: se la stima supera lo spazio libero, la conversione viene interrotta *prima* di iniziare (nessun lavoro di compressione, nessun file parziale).
- **Avviso se lo spazio è stretto**: se lo spazio libero è entro il 10% dalla stima, viene emesso un avviso ma la conversione procede (la stima è conservativa).
- **`--no-space-check`** disabilita interamente il controllo per chi prefersse gestire lo spazio a mano.

### Applicazione TUI interattiva

`kyl4conv.exe --tui` (senza argomenti) apre un'applicazione a schermo intero guidata da tastiera:

1. **Browser** — sfoglia le cartelle e scegli l'input (cartella, `.zar`, `.exfat`, `.ffpfsc`, `.ffpkg`, `.pkg`). Le directory sono elencate per prime, poi i file con dimensione e tipo. Frecce per navigare, Invio per aprire/selezionare, Esc/Backspace per risali, `q` per uscire.
2. **Opzioni** — imposta `hc_level` (Frecce sinistra/destra), i thread (`auto` o un numero) e la verifica on/off. Invio per continuare, Esc per tornare al browser.
3. **Conferma** — riepilogo del piano; Invio avvia la conversione (l'app esce dal buffer alternativo e il motore stampa il suo avanzamento sulla console normale), Esc per tornare alle opzioni.
4. **Risultati** — esito (OK/FAIL) e come continuare; un tasto per tornare al browser, `q` per uscire.

L'app non si attiva se stdout non è una console reale (output redirectato/piping): in quel caso `--tui` senza argomenti stampa un avviso e chiede di usare la CLI.

- **Nome dell'output** (quando `[out.lz4.zar]` è omesso): il percorso risolto è sempre stampato prima dell'avvio della conversione (`Output: ...`).
  - Input file → nome del file di input con l'estensione sostituita da `.lz4.zar` (`.zar`, `.exfat`, `.ffpfsc`, `.ffpkg` rimossi; `.lz4.zar` esiste già = invariato). Se il file esiste già viene chiesto conferma di overwrite.
  - Input cartella → `<nome cartella>.lz4.zar` accanto alla cartella (per la root di un'unità: `archive.lz4.zar` in quella root).
  - Input e output non possono coincidere.
- **Sicurezza:** ogni conversione da `.zar` verifica l'hash di integrità SHA-256 dell'archivio di input prima di convertirlo (rileva file corrotti). Ogni blocco LZ4-HC compresso viene decompresso e confrontato byte-per-byte prima della scrittura (disattivabile con `--no-verify`). In caso di errore il file di output incompleto viene chiuso ed eliminato.

### `.pkg` (debug package PS5) — conversione diretta

`kyl4conv.exe` rileva i `.pkg` debug (magic FIH/LIH a offset 0) e, quando il package porta un'immagine interna di gioco, la **converte direttamente** in `.lz4.zar`: apre la PFS esterna, ricostruisce l'immagine interna logica (layout NAPS + decompressione Oodle Kraken) e passa i file di gioco through il pipeline LZ4-HC/KYL4 esistente, senza file temporanei.

Il percorso di conversione:

1. **PFS esterna** (`src/pfs.h`) — walk ricorsivo superblock → tabella dinode → dirent; i file si leggono through le block list (direct + indirect, fino a 3 livelli). L'immagine esterna dei debug package usata da questo tool è in plaintext (seed `PPRPLAIN-NOAUTH!`).
2. **Immagine interna** (`src/pkg_inner.h`) — il file `naps_pkg_layout.dat` descrive come `pfs_image.dat` (una serie di span raw / compressi Kraken / deduplicati) si espande nell'immagine logica. `InnerMount` ricostruisce l'immagine *lazily*: tiene la tabella degli span e decomprime solo quelli letti (cache piccola), quindi un'immagine da centinaia di GB costa pochi MB di RAM.
3. **Filesystem interno** (`src/pfs.h`, `InnerReader`) — PFS semplificato (inode 0xA8, offset logico diretto per i file); il walker(enumera i file sotto `uroot`) alimenta lo stesso `TreeBuilder`/pipeline degli altri formati.
4. **Decompressione Kraken** (`src/kraken.h`) — decoder header-only C++20 dei chunk Kraken (newLZ/Oodle): tipi raw + Huffman. **Componente GPL-3.0** —vedi `third_party/Kraken-NOTICE.md`.

I `.pkg` **senza** immagine interna (metadata-only, es. Ghost.of.Yotei) vengono ispezionati (tipo di container, content-id, entry metadata) e riportati come "nothing to pack" (exit code 4), non convertiti. I `.pkg` **retail** (signed byte `0x80`) sono fuori scope: il loro contenuto è cifrato con una chiave provisionata della console, non disponibile.

**Limitazione attuale:** solo la PFS esterna in **plaintext** è cablata. La path XTS (immagine esterna cifrata AES-XTS, key ladder EKPFS in `src/pkg_crypto.h`) è implementata e testata a livello di primitive (12/12) ma non ancora collegata alla conversione — i debug package conseed `PPRPLAIN-NOAUTH!` funzionano oggi; quelli XTS-encrypted no (ancora).

Per i dump di gioco usare anche `.ffpkg` (UFS2), `.ffpfsc`, `.exfat` o una cartella già estratta.

## Verifica archivi (`kyl4-ztest.exe`)

Legge gli archivi tramite `ZArchiveReader` patchato KYL4. Entrambi gli archivi vengono verificati tramite l'hash SHA-256 del footer prima del confronto; i file vengono confrontati per dimensione + hash FNV-1a:

```cmd
:: confronto tra due archivi (tutti i file, o solo quelli elencati)
kyl4-ztest.exe ARCH1.zar ARCH2.lz4.zar [file1 file2 ...]

:: verifica di ogni file su disco contro l'archivio
kyl4-ztest.exe --verify-dir C:\Games\GIOCO C:\Games\GIOCO.lz4.zar
```

`--verify-dir` segnala per ogni file l'esito (OK / MISMATCH con motivo: `missing-or-unreadable-in-archive`, `size-mismatch`, `hash-mismatch`) e controlla anche il conteggio dei file; termina con `ALL <n> FILES OK` se tutto torna.

## `zarchive.exe`

Tool standard di Exzap/ZArchive (per creare/estrarre `.zar` zstd classici), compilato dal sorgente vendored in `third_party/zarchive`.

## Architettura

- **Reader nativi C++** per ciascun formato, header-only e senza dipendenze: `exfat.h` (exFAT: FAT chain, entry set 0x85/0xC0/0xC1), `ffpfsc.h` (PFS + PFSC zlib), `ufs2.h` (UFS2/FFPKG, albero di puntatori FFS), `pkg.h` (struttura `.pkg`: FIH/CNT), `pfs.h` (PFS esterna + `InnerReader` interno), `pkg_inner.h` (layout NAPS + `InnerMount` lazy), `kraken.h` (decoder Kraken/newLZ, **GPL-3.0**). Ognuno è random-access e progettuale a feed del pipeline blocco-per-blocco, senza scompattare l'intera immagine.
- **Pipeline streaming LZ4-HC/KYL4**: i byte dei file vengono streammati in batches da 2048 blocchi da 64 KiB (128 MiB) attraverso un `BatchReader` con anello a 2 slot (prefetch asincro), compressi con LZ4-HC su thread multipli (`lz4_compress_blocks`), opzionalmente round-trip verificati, e scritti come ZArchive KYL4 (`WinOutWriter`: offset records, name table, file tree BFS, footer con hash SHA-256 d'integrità).
- **Dipendenze vendored** (`third_party/`): zstd, lz4/lz4hc, miniz (sottoinsieme DEFLATE zlib per i blocchi PFSC), zarchive (reader/writer KYL4 + SHA-256).
- **Status/progress** (`status.h` + `tui.h`): righe di fase colorate e barra di avanzamento live (throughput + ETA) quando l'output è una console reale; fallback a righe plain quando redirectata. `--tui` con un input attiva una dashboard a schermo intero (buffer alternativo VT) che replica gli aggiornamenti per batch.
- **App TUI interattiva** (`tui_app.h`): `--tui` senza argomenti apre un'applicazione a schermo intero guidata da tastiera (browser file → opzioni → conversione → risultati) che incapsula il motore di conversione esistente; si disattiva automaticamente se stdout non è una console.
- **Crittografia `.pkg`** (`pkg_crypto.h`): primitive CNG di Windows (SHA3-256, HMAC-SHA256, AES-128) e la key ladder EKPFS/XTS per l'immagine PFS esterna dei debug package; testata con vettori NIST/RFC/FIPS in `tests/pkg_crypto_test.cpp`.

## Ricompilazione

Avvia `build.cmd` dalla root del progetto: richiede **CMake**, **Ninja** e **git** sul `PATH` e produce `build\kyl4conv.exe`, `build\kyl4-ztest.exe`, `build\zarchive.exe`. Lo script recupera da solo le dipendenze in `third_party\` (lz4, zstd, miniz, zarchive, Packwright, a ref pin­nate) se mancano, le aggiorna al ref pinnsato se presenti, verifica i marker di versione e riapplica le patch locali di zarchive (`patches/zarchive.patch`); con `KYL4_SKIP_DEPS=1` si omette il recupero. La toolchain C/C++ viene selezionata in questo ordine:

1. **MinGW-w64 portatile** in `.toolchain\mingw64` (se presente).
2. **MSVC** via Visual Studio o Build Tools, individuato con `vswhere` (componente VC Tools x86/x64; riutilizza l'ambiente VS se già presente).
3. **MinGW-w64** già installato nel sistema (sul `PATH`).

Entrambe le toolchain producono eseguibili che funzionano; con MinGW i binari sono linkati staticamente (`-static -static-libgcc -static-libstdc++`) e non richiedono DLL esterno.

## Licenze e attribuzioni

- **Decoder Kraken** (`src/kraken.h`): port C++20 del decoder Kraken (newLZ/Oodle) del progetto Packwright / LibProsperoPkg (SvenGDK), distribuito sotto **GPL-3.0-or-later**.vedi `third_party/Kraken-NOTICE.md` per l'attribuzione completa. La componente Kraken del progetto eredita la licenza GPL-3.0.
- **Dipendenze vendored** (`third_party/`): zstd (BSD), lz4 (BSD/GPL-2 dual), miniz (public domain / Unlicense), zarchive (vedi il proprio NOTICE). Ognuna mantiene la propria licenza.
- **Reader/pipeline originali** (`src/*.h`, `src/kyl4conv.cpp`): parte del progetto kyl4conv-win.