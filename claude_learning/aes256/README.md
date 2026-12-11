# aes256: AES-256-GCM file encryption (C, Windows)

A small C program that encrypts and decrypts files of any size with
AES-256-GCM. It uses Windows' built-in crypto library (CNG, `bcrypt.dll`), so
there's nothing to install, and CNG uses the CPU's AES-NI instructions.

## Build

You need the Visual Studio C++ Build Tools (MSVC). From PowerShell:

```powershell
.\claude_learning\aes256\build.bat
```

This produces `claude_learning\aes256\aes256.exe`. The script finds Visual Studio on its own
through `vswhere`.

## Run: interactive menu

Run it with no arguments, or double-click `aes256.exe`:

```powershell
.\claude_learning\aes256\aes256.exe
```

```
  1  Encrypt a file
  2  Decrypt a file
  3  Test a file  (encrypt -> decrypt -> verify)
  4  How it works
  0  Exit
```

- You can type a file path or drag the file into the window. The surrounding
  quotes are removed for you.
- Press Enter at "Save as" to use the default name: `file.txt` encrypts to
  `file.txt.enc`, and `file.txt.enc` decrypts to `file.decrypted.txt`.
- Option 3 is a self-check on any file. It encrypts the file, decrypts it
  again, and compares SHA-256 hashes. It also checks that a wrong password and
  a file with one bit changed are both rejected. Your file is only read; the
  temporary copies go next to it and are deleted afterwards. You need about
  twice the file's size free on disk.

## Run: command line

```powershell
.\claude_learning\aes256\aes256.exe enc input.txt input.txt.enc
.\claude_learning\aes256\aes256.exe dec input.txt.enc output.txt
```

- Add `-f` to overwrite an existing output file.
- The password is typed at a hidden prompt; when encrypting you type it twice.
- For scripts, set `AES256_PASSWORD` to skip the prompt. Anything that can
  read your environment can read the password, so use this only for testing.
- The exit code is 0 on success, 1 on any error (wrong password, corrupted
  file, ...) and 2 for usage mistakes.

Check that a round trip worked (prints `True`):

```powershell
(Get-FileHash input.txt).Hash -eq (Get-FileHash output.txt).Hash
```

## How it works

| Part | Choice | Why |
|---|---|---|
| Cipher | AES-256-GCM | Encrypts and authenticates: any change to the file is detected. |
| Key | PBKDF2-HMAC-SHA256, 600,000 iterations, random 16-byte salt | Makes each password guess slow (about 0.1–0.4 s). |
| Chunks | 4 MiB | Memory use stays flat for any file size. |
| Nonce (12 bytes) | 7 random bytes, then a 4-byte chunk counter, then a 1-byte "last chunk" flag | Chunks can't be reordered, dropped, truncated or extended without detection. |
| Output | written to `<name>.part`, renamed when done | A wrong password or a corrupted file never leaves half-written output. |

File layout:

```
header (39 bytes): "AES256G1" | chunk size (u32 LE) | iterations (u32 LE) | salt (16) | nonce prefix (7)
then per chunk:   ciphertext (up to 4 MiB) | GCM tag (16)
```

The header is authenticated as GCM "additional data" on every chunk. An
encrypted file is 39 bytes bigger than the original, plus 16 bytes per 4 MiB
chunk (about 8 KB for a 2 GiB file).

## Speed on this machine

Measured on generated text files of 1–2 GiB. Results vary a lot between runs:

| | Encrypt | Decrypt |
|---|---|---|
| AES-256-GCM alone | ~1.9–9 GB/s | ~1.9–5 GB/s |
| Including disk read/write | ~170–900 MiB/s | ~125–750 MiB/s |

The encryption itself is very fast; on large files the time is mostly disk
I/O. The higher figures come from runs where the file was still in the
Windows file cache.

## Limits and notes

- Windows only, because it uses the CNG API.
- This is a learning project: no third party has reviewed it. Use a
  well-known tool (age, GnuPG, 7-Zip AES) for data that matters.
- If you forget the password, the data can't be recovered.
