# Limit Order Book Exchange

A C++20 limit order book matching engine. See [SPEC.md](SPEC.md) for the design.

## Windows setup

The project uses only the C++ standard library, so a compiler is the only dependency.
It must support C++20 and `__int128`; Visual Studio's `cl` does not support `__int128`.

1. Install MSYS2 (PowerShell):

   ```powershell
   winget install MSYS2.MSYS2
   ```

2. Install Clang (**MSYS2 CLANG64** terminal):

   ```bash
   pacman -S mingw-w64-clang-x86_64-toolchain
   ```

3. Add Clang to your user PATH (PowerShell), then restart VS Code:

   ```powershell
   [Environment]::SetEnvironmentVariable('Path', [Environment]::GetEnvironmentVariable('Path','User') + ';C:\msys64\clang64\bin', 'User')
   ```

4. Check it in a new terminal: `clang++ --version`

## Build and run

Run from the project root in PowerShell.

```powershell
New-Item -ItemType Directory -Force build
```

Unit tests:

```powershell
clang++ -std=c++20 -O0 -g "-fsanitize=address,undefined" -Iinclude src/order_book.cpp tests/test_order_book.cpp -o build/tests.exe
.\build\tests.exe
```

Event log tests (schema and column meanings: [event_log.hpp](include/lob/event_log.hpp)):

```powershell
clang++ -std=c++20 -O0 -g "-fsanitize=address,undefined" -Iinclude src/order_book.cpp tests/test_event_log.cpp -o build/event_log_tests.exe
.\build\event_log_tests.exe
```

Fuzz test (options: `--seed`, `--ops`, `--stop`, `--every`, `--verbose`):

```powershell
clang++ -std=c++20 -O1 -g "-fsanitize=address,undefined" -Iinclude src/order_book.cpp tests/fuzz_order_book.cpp -o build/fuzz.exe
.\build\fuzz.exe
```

`order_book.cpp` has no `main()`, so compile it together with one of the test files.

## VS Code

`.vscode/` is ignored by Git, so set this up on each machine: install the C/C++ extension,
run **C/C++: Edit Configurations (UI)**, and set:

- Compiler path: `C:/msys64/clang64/bin/clang++.exe`
- Include path: `${workspaceFolder}/include`
- C++ standard: `c++20`
- IntelliSense mode: `windows-clang-x64`
