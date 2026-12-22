# API Compatibility

Pengy works with any OpenAI-compatible API. Here are the providers and configurations that have been tested.

## Provider reference

| Service | Base URL | Key required | Notes |
|---------|----------|-------------|-------|
| **OpenAI** | `https://api.openai.com/v1` | ✅ | Full support: GPT-4o, GPT-4, o-series, reasoning, vision |
| **Ollama** | `http://localhost:11434/v1` | ❌ (anything works) | Local models. Tested with llama3, gemma, mistral, qwen, llava |
| **LM Studio** | `http://localhost:1234/v1` | ❌ (anything works) | Local models. Experimental tool calling since v0.2.9+ |
| **vLLM** | `http://localhost:8000/v1` | ❌ (anything works) | Local/self-hosted. Tool calling added 2025. Production-grade |
| **llama.cpp** | `http://localhost:8080/v1` | ❌ (anything works) | Local via `llama-server`. Tool calling & vision supported |
| **OpenRouter** | `https://openrouter.ai/api/v1` | ✅ | Gateway to 200+ models. Supports reasoning, vision |
| **Groq** | `https://api.groq.com/openai/v1` | ✅ | Fast inference. Tested with llama3, mixtral, gemma, llama vision |
| **Fireworks AI** | `https://api.fireworks.ai/inference/v1` | ✅ | OpenAI-compatible. Tool calling, vision, fine-tuning. Supports MCP |
| **Together AI** | `https://api.together.xyz/v1` | ✅ | OpenAI-compatible. Chat, vision, images, embeddings, speech |
| **Anthropic (direct)** | `https://api.anthropic.com/v1` | ✅ | OpenAI-compatible layer on the Claude API: chat, streaming, tools, vision. No prompt caching or thinking. See "Using Claude directly" below |

## Feature support by provider

| Feature | OpenAI | Ollama | LM Studio | vLLM | llama.cpp | OpenRouter | Groq | Fireworks | Together |
|---------|--------|--------|-----------|------|-----------|------------|------|-----------|----------|
| Basic chat | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| Tool calling | ✅ | ✅ | ⚠️ exp. | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| Streaming | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| Model discovery | ✅ | ✅ | ❌ | ✅ | ⚠️ | ✅ | ✅ | ✅ | ✅ |
| Reasoning effort | ✅ | ❌ | ❌ | ❌ | ❌ | ✅ | ❌ | ❌ | ❌ |
| Vision/images | ✅ | ✅ | ⚠️ model-dep. | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |

PengyCPP streams replies by default (`stream: true`). Every provider above supports SSE streaming; if a proxy or gateway in front of one mishandles it, turn streaming off in Settings → UI (or set `"stream": false` in `settings.json`) and replies arrive in one batch instead.

## Using Claude directly, without a proxy

Pengy speaks the OpenAI chat completions wire format only. That is still enough
to use Claude directly: Anthropic ships an OpenAI-compatible layer on its own
API, so no translation proxy is required. Pengy does **not** speak the native
Anthropic Messages format, and the OpenAI Responses API is likewise reachable
only through a proxy.

Setup (verified 2026-12-05 against Anthropic's
[OpenAI SDK compatibility docs](https://docs.anthropic.com/en/docs/cli-sdks-libraries/libraries/openai-sdk)):

- **Base URL:** `https://api.anthropic.com/v1`
- **API key:** your Anthropic API key (sent as a Bearer token)
- **Model:** any Claude model id

What the compatibility layer supports:

| | |
|---|---|
| ✅ Fully supported | Chat, streaming, tool calling (`parallel_tool_calls` included), vision (`image_url` parts) |
| ⚠️ Silently ignored | `reasoning_effort`, image `detail`, function `strict`, `seed`, `logit_bias`, and most other OpenAI-only fields |
| ❌ Returns 400 | `response_format` other than `json_schema` with `strict: true`; `input_audio`/`file` content parts; setting both `temperature` and `top_p`; forced `tool_choice` (`"required"` or a named function) on some newer models |
| ✖ Not available | Prompt caching, extended/preserved thinking, PDF processing, citations |

None of the ❌ cases is a Pengy default: Pengy sends `tool_choice: "auto"`,
sends no `temperature`/`top_p`/`response_format`, and only sends
`reasoning_effort` when you configure it (which the compatibility layer
ignores). So Pengy works against this endpoint out of the box, including tool
calling and image attachments.

If you need the features marked ✖ (prompt caching, thinking, PDFs), reach
Claude through `openai-proxy` instead: it translates chat completions to the
native Anthropic Messages API, where those features exist. The same is true in
reverse for OpenAI's Responses API. Gateway services in the table above
(OpenRouter, Fireworks, Together) also serve Claude models over plain chat
completions if you prefer not to run anything yourself.

## Setting up a local endpoint

### Ollama

```bash
ollama pull llama3
ollama serve
# Set base_url to http://localhost:11434/v1
```

### LM Studio

1. Download and install LM Studio
2. Load a model
3. Enable the local API server
4. Set base_url to `http://localhost:1234/v1`

LM Studio's tool calling is experimental. Some models work, some don't.

### vLLM

```bash
vllm serve meta-llama/Llama-3.1-8B-Instruct
# Set base_url to http://localhost:8000/v1
```

### llama.cpp

```bash
# Build with server support, then:
llama-server -m path/to/model.gguf --port 8080

# For vision models, add the multimodal projection:
llama-server -m path/to/model.gguf --mmproj path/to/mmproj.gguf --port 8080

# Set base_url to http://localhost:8080/v1
```

Uses the OpenAI chat completions format. Tool calling works via JSON schema. For model discovery, `llama-server` reports the model you loaded — it's single-model by default, so discovery is straightforward.

## Notes

### Opaque proxy continuation state

When using `openai-proxy`, Pengy preserves `reasoning_details` envelopes tagged
`openai-proxy/reasoning-v1` even with `preserve_reasoning` disabled. These opaque
native output blocks are saved with assistant messages and returned on tool
round-trips and resumed chats; they are not rendered as assistant text.

Changing the selected proxy model removes the tagged envelope from outgoing
request copies only, leaving saved history intact. The proxy validates the
upstream provider/model identity and performs native Responses/Messages replay.
Untagged reasoning fields still follow the existing preservation preference.


- **Local endpoint API keys:** Ollama, LM Studio, vLLM, and llama.cpp don't validate API keys, but Pengy requires one to be set. Use any string (e.g. `sk-local`).
- **Reasoning models:** OpenAI o-series, Claude (via OpenRouter), and some Qwen models support reasoning traces. Set `reasoning_effort` to control detail level.
- **Rate limits:** Cloud providers have rate limits on free tiers. Exponential backoff is built in — Pengy retries 429/529 responses automatically.
- **Tool calling quirks:** Not all models do it well, even if the provider supports it. Smaller models (3B–8B params) often struggle with multi-turn tool use. If tools aren't being called, try a larger model.

## Native proxy adapters and image recovery

When using `openai-proxy` with a native Responses/Anthropic route, user image
parts are translated by the proxy, not discarded. Responses preserves image
URLs/data URLs and `auto`/`low`/`high` detail; Anthropic accepts URL/base64 image
sources but rejects explicit non-auto detail. Other unsupported content and
malformed requests produce structured local errors with `source: openai-proxy`.

Pengy retries without images only for an explicit unsupported-image-input error
(or the original proxy's exact text-only error). The retry changes the outgoing
request copy only, preserving stored attachments and opaque reasoning/tool
state, and tells the model that the images were **not inspected**. Adapter
limitations are not presented as proof that the model lacks vision. Invalid
images, unsupported formats/detail, audio/options, context errors, and unrelated
HTTP 400s are not silently converted into text-only success.

Rejected images remain omitted on subsequent tool rounds without changing the
stored transcript. The endpoint/model cache described below extends suppression
to future turns on that same route.


### Remembered image-input rejection

When an API explicitly rejects image inputs as unsupported, Pengy remembers that
observation for the exact endpoint + requested model. The key trims surrounding
endpoint whitespace and trailing slashes; endpoint path and model casing remain
significant. An alias such as `fast` is its own requested-model key.

The cache is stored under `<config>/image_rejections/`, in one atomic JSON file
per route (SHA-256 of the compact JSON `[endpoint, model]`). Its schema is shared
by the Python, C++, and Rust editions. Only confirmed unsupported-image errors
set it; bad URLs/formats, unrelated 400s, and transport errors do not.

Known-rejected routes receive text/metadata only across future turns and
restarts, including images loaded by `read_image`. Stored attachments and
original transcript content are not deleted. Switching to another endpoint or
model allows images to be sent again. The request includes one omission notice
beside the first removed image, not a repeated message at each tool result.

To retry a route after its capability or alias target changes, remove its entry
or delete the `image_rejections` cache directory. This cache is an observation of
a route, **not** a declaration that the underlying model has no vision.
