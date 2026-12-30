# Native OmniVoice API

The client API is `Ext.OmniVoice` version 4. Use MazzleLib for speech with automatic facial coordination. The native API itself plays audio and supplies analysis data.

```lua
local id, err = ML_Speech_Speak("We should keep moving.", {
    backend = "omnivoice", producer = "MyMod", voice = "bg3-narrator"
})
```

Use `ML_Speech_GetBackends().omnivoice` to check availability and readiness. Pass the original producer and ID to `ML_Speech_Cancel`. The provider remains bound to each accepted job until release, even when the selected output changes.

## Direct native functions

- `Status()` returns JSON with capable, reason, state, detail, decoder_mode and voice_preparation. `Configure(stream)` requests warmup. The native worker loads the model and performs reference transcription as needed.
- `InstallVoice(id, bytes)` queues a WAV, Ogg or supported WEM and returns a setup ID. Use `PollVoice(id)` for JSON status and the decoded path. `Voices()` returns a JSON map of IDs to WAV paths. `CancelVoiceSetup()` cancels outstanding imports.
- `PrepareVoices(json)` accepts arrays of absolute WAV paths named voices and resident. Resident paths must also appear in voices. It prepares local samples and English transcripts.
- `Speak(json)` returns a numeric ID or nil and an error. Required text is 1–2,000 UTF-8 bytes. Optional fields are voice (absolute WAV path, up to 30 seconds and 16 MiB), volume (0–1), seed (unsigned 32-bit integer), await_start, stream, stream_audio_file, lip_sync (Audio2Face or OVR2Viseme) and cinematic_slot (1–130, held full speech only). Streaming splits long text into chunks for sequential inference. Maximum four outstanding jobs.
- `Poll(id, afterRevision)` returns JSON with state, position and duration in seconds, audio_path, revision, cues, finished, starved, and cinematic_file. Start at revision zero and pass the last revision to obtain only new cues. A held recording waits at ready. A stream may be ready before generation finishes.
- `Resume(id)` starts held audio or resumes paused playback. `Pause(id)` pauses playback. `Clock(id)` returns seconds, state, and starvation. `Timeline(id)` returns full-line OVR timing JSON when available.
- `Cancel(id)` stops the request. `Release(id)` retires it and removes transient analysis files. `StopAll()` resets native speech jobs. Do not retain IDs across Lua resets.

## Model lifetime

`Unload()` queues asynchronous model release on the synthesis worker. It clears pending background voice preparation and warmup. Accepted speech finishes synthesis and retains playback, clocks and held audio until normal release. Disk caches and streaming preferences survive. `Status().unload_pending` in the decoded JSON remains true through teardown, including the `unloading` state. Once idle, `Configure(stream)` or a new speech request can reload the model. Calling Configure during teardown requests a reload. Older API v4 builds may omit Unload and the status field.

## Vulkan device status

After first model selection, `Status()` reports `gpu_index` (the GGML Vulkan index), `gpu_name` and `gpu_selection`. Before selection the index is -1 and the method is `uninitialized`. The method is `single_gpu` for a single visible device. With several devices, the worker matches Windows adapter LUIDs using BG3 process 3D activity (`bg3_3d_time`), then process memory use (`process_memory`), Windows preference (`high_performance`), or the first visible Vulkan device (`vulkan_default`). The selection persists across model unloads. An older `audiocpp.dll` reports `legacy_runtime` and keeps Vulkan index 0.

Memory-related worker failures include the reported allocation type, original error, selected GPU, local process usage/budget and available commit when available. The native log and normal failure details carry this information. Device loss with at least 95% of the local budget in use is flagged as possible GPU memory pressure. A device allocation failure alone does not prove that physical VRAM was exhausted.

## Optional native diagnostics

Client Lua can check for `Ext.OmniVoice.Diagnostics` and call it with no arguments.
It returns a JSON string or `nil, error`. Earlier releases omit this method.
Read it when opening a support report. It does not start a model or request audio.

Schema 1 includes `schema`, `version`, `se_target` and `state`. The boolean
`capable` reports whether the provider can accept work. The speech API remains v4.

After device selection, `gpu_index`, `gpu_name`, `gpu_selection` and
`gpu_luid` are available when known. Compare only the 16-digit hexadecimal LUID
within the same Windows session. Backend device indices are unrelated.

The optional `last_failure` object is historical across retries and Lua resets.
It includes `stage`, `code`, `age_ms` and `restart_required` at the time of failure.
An optional `asset` identifies a package file. Missing fields mean unknown.
No line text, voice paths or raw driver messages are included.
When available, `used_bytes` and `budget_bytes` describe local GPU memory for the
process at failure. `pressure` indicates usage at or above 95% of that budget.
Pressure alone does not establish the cause of a device failure.
`commit_free_bytes` reports available commit at failure.
The Vulkan backend can also supply `vk_result` and the requested buffer size in `request_bytes`.
