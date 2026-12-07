# kyl4conv-win

Porting nativo per Windows di `kyl4conv` (da [MastaG/KytyPS5-Native](https://github.com/MastaG/KytyPS5-Native), PR #9 / branch `bc250`) per creare e verificare archivi **KYL4** (`.lz4.zar`, formato ZArchive con blocchi LZ4-HC) direttamente su Windows senza WSL o dipendenze DLL esterne.

## Eseguibili compilati (`build\`)
- `kyl4conv.exe` — crea archivi KYL4 `.lz4.zar`:
  - **Drag & drop:** trascina direttamente una cartella di gioco o un `.zar` sopra `kyl4conv.exe` (creerà `<nome>.lz4.zar` nella stessa cartella e manterrà la finestra aperta alla fine).
  - **Da un `.zar` esistente (zstd → KYL4):**
    ```cmd
    kyl4conv.exe GIOCO.zar GIOCO.lz4.zar [hc_level=6] [threads=auto] [--no-verify]
    ```
  - **Direttamente da una cartella di gioco (cartella → KYL4 in un solo passaggio):**
    ```cmd
    kyl4conv.exe C:\Games\GIOCO C:\Games\GIOCO.lz4.zar [hc_level=6] [threads=auto] [--no-verify]
    ```
  - **Opzioni:**
    - `hc_level=N` — livello compressione LZ4-HC (2..12, default 6; più alto = rapporto migliore, più lento).
    - `threads=N|auto` — thread di compressione (default: tutti i thread hardware della CPU; `auto` equivale al default).
    - `--no-verify` — salta la verifica di integrità SHA-256 dell'input e i round-trip di verifica per blocco (più veloce, meno sicuro).
    - `--help`, `-h`, `/?` — mostra l'uso.
  - **Sicurezza:** ogni conversione verifica l'hash di integrità SHA-256 dell'archivio `.zar` di input prima di convertirlo (rileva file corrotti). Ogni blocco LZ4-HC viene decompresso e confrontato byte-per-byte prima della scrittura (disattivabile con `--no-verify`). In caso di errore il file di output incompleto viene eliminato.
- `kyl4-ztest.exe` — verifica l'integrità leggendo l'archivio tramite `ZArchiveReader` patchato KYL4:
  ```cmd
  kyl4-ztest.exe GIOCO.zar GIOCO.lz4.zar
  kyl4-ztest.exe --verify-dir C:\Games\GIOCO C:\Games\GIOCO.lz4.zar
  ```
  Entrambi gli archivi vengono verificati tramite hash SHA-256 del footer prima del confronto.
- `zarchive.exe` — tool standard di Exzap/ZArchive (per creare/estrarre `.zar` zstd classici).

## Ricompilazione
Avvia `build.bat`. Richiede CMake e Ninja sul `PATH`. La toolchain C/C++ viene selezionata in questo ordine:
1. **MinGW-w64 portatile** in `.toolchain\mingw64` (se presente).
2. **MSVC** via Visual Studio o Build Tools, individuato con `vswhere` (workload "Desktop development with C++").
3. **MinGW-w64** già installato nel sistema (sul `PATH`).

Entrambe le toolchain producono eseguibili che funzionano; con MinGW i binari sono linkati staticamente (`-static -static-libgcc -static-libstdc++`) e non richiedono DLL esterno.