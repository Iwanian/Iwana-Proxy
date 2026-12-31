# Windows build

The Windows app is a native Win32 C++ application. The GitHub Actions workflow
builds an x64 executable on pushes to `main`, pull requests, and `v*` tags.
Every run uploads `IwanaProxy-Windows-x64`; a `v*` tag also attaches the EXE to
the GitHub release.

To build locally, open an x64 Visual Studio Developer Command Prompt and run
these commands from the `Windows` directory:

```bat
if not exist dist mkdir dist
rc /nologo /fo dist\app.res src\app.rc
cl /nologo /std:c++17 /O2 /EHsc /DUNICODE /D_UNICODE src\main.cpp dist\app.res /Fe:dist\IwanaProxy.exe /link /SUBSYSTEM:WINDOWS user32.lib ole32.lib gdiplus.lib shell32.lib wininet.lib ws2_32.lib bcrypt.lib
```

## Telegram connection check

Proxy ranking and the manual connection test send an MTProto `req_pq_multi`
probe through the proxy and require a `resPQ` response with the matching
nonce. The check targets Telegram data center 2, needs no Telegram account,
and measures the round trip from the current network. It supports ordinary
16-byte hexadecimal secrets and `dd` tagged secrets. `ee` FakeTLS secrets are
reported as unsupported and are never marked as verified.

A successful handshake confirms Telegram protocol reachability at test time.
It does not prove that a proxy will keep working, sustain large transfers, or
serve every Telegram data center.
