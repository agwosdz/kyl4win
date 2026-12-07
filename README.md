# kyl4conv-win

Porting nativo per Windows di `kyl4conv` (da [MastaG/KytyPS5-Native](https://github.com/MastaG/KytyPS5-Native), PR #9 / branch `bc250`) per creare e verificare archivi **KYL4** (`.lz4.zar`, formato ZArchive con blocchi LZ4-HC) direttamente su Windows senza WSL o dipendenze DLL esterne.

## Eseguibili compilati (`build\`)
- `kyl4conv.exe` — crea archivi KYL4 `.lz4.zar`:
  - **Drag & drop:** trascina direttamente una cartella di gioco o un `.zar` sopra `kyl4conv.exe` (creerà `<nome>.lz4.zar` nella stessa cartella e manterrà la finestra aperta alla fine).
  - **Da un `.zar` esistente (zstd → KYL4):**
    ```cmd
    kyl4conv.exe GIOCO.zar GIOCO.lz4.zar [hc_level=6] [threads=auto]
    ```
  - **Direttamente da una cartella di gioco (cartella → KYL4 in un solo passaggio):**
    ```cmd
    kyl4conv.exe C:\Games\GIOCO C:\Games\GIOCO.lz4.zar [hc_level=6] [threads=auto]
    ```
- `kyl4-ztest.exe` — verifica l'integrità leggendo l'archivio tramite `ZArchiveReader` patchato KYL4:
  ```cmd
  kyl4-ztest.exe GIOCO.zar GIOCO.lz4.zar
  kyl4-ztest.exe --verify-dir C:\Games\GIOCO C:\Games\GIOCO.lz4.zar
  ```
- `zarchive.exe` — tool standard di Exzap/ZArchive (per creare/estrarre `.zar` zstd classici).

## Ricompilazione
Avvia `build.bat` (usa il compilatore portatile in `.toolchain\mingw64`).
