# Petra AI

PetraOS ships with an optional, local-first AI stack built directly into the OS. Everything can be disabled globally in **Settings**.

| Feature | How It Works |
|---|---|
| **Chat & Quick Answers** | `chat.exe` saves conversations locally with token/context telemetry; typing `? your question` in `Super+Space` opens a quick answer popup |
| **Local Models (PetraLLM)** | Runs GGUF files from `C:\models` using custom RDNA 2 Wave32 GPU shaders on an RX 6900 XT (or AVX2 on CPU). Tested with **Qwen 2.5** and **Qwen4-35B-A3B** (hybrid VRAM + RAM + NVMe streaming) |
| **Cloud Providers (Optional)** | Supports OpenAI, Anthropic, Google Gemini, or any custom HTTP endpoint alongside local models |
| **Kernel Computer Use** | Reads window text, controls, and dialogs directly from the kernel (`PetraUiTreeQuery` / `PetraUiSendInput`) without screenshots—can open programs, click, type, edit files, and run commands |
| **Compatibility Shims** | When a Windows program hits an unimplemented API, **Settings > Compatibility** or `shimfix.exe` can generate a user-mode fallback shim DLL (`C:\PetraOS\shims\`) |
| **Program AI Bus** | Any app can talk to the shared AI daemon over the named pipe `\\.\pipe\ai` |

## Security & Privacy

- **Explicit Permissions:** Action groups default to *Ask* (configurable to *Off*, *Ask*, or *Allow* in Settings). UIPI prevents any program from injecting input into `chat.exe` or `settings.exe`.
- **Kernel Privacy Path Tags:** `W:\` and `C:\private` (plus any custom paths you add in **Settings > Privacy**) are kernel-protected. Any process that reads a protected path loses outbound network access until it exits, and AI conversations referencing protected content are forced to stay strictly local.
- **Transactional Sandboxes:** Programs run under `tx run` execute in a copy-on-write sandbox with network access blocked by default; you inspect the diff and choose to Commit or Discard changes.
