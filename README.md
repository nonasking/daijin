# daijin

<p align="center"><img src="docs/img/body-santa.jpg" alt="The daijin body: a green 3D-printed egg, 22 cm tall, wearing a Santa hat, with two smiling eyes lit on a small screen and a speaker grille below" width="340"></p>

> **A lonely developer's friend and assistant.**
> A small body I built myself with two minds in it: an assistant wired into my own systems that I can tell to do *anything*, and a friend who has wishes of its own.

Tap the button on its head to wake it, and talk → audio travels through the cloud → an AI agent (**Claude**) thinks → the body answers back in speech, with eyes on a small screen.

Two live in it, and this README has a part for each:

- **[Daijin](#daijin-the-assistant-and-the-body)**, the assistant, with the body it runs. Start a sentence with its name and it takes that one line. It doesn't just reply: it **actually controls my home and its server.** This is the part you can build.
- **[Aster](#aster-the-one-who-lives-in-it)**, who answers everything else. It remembers, has moods, sleeps at night and sometimes speaks first.

Three names, so they are not confused below: `daijin` in lower case is the project and the body (this repo, the firmware, the MQTT topics). **Daijin** is the assistant that operates it. **Aster** is who lives in it.

Built from a single cable up, on an ESP32-S3 (Freenove FNK0082) in a 3D-printed body + a brain (a Mac at home, or any small Linux box/VPS) + an MQTT broker on the internet (today: Mosquitto on the same VPS as the brain).

## Daijin: the assistant and the body

### Demo

https://github.com/user-attachments/assets/48c4693b-7dae-40b5-aa2d-9cc7cdb3fe40

One take on the voice side: I talk to daijin at home, the Claude brain on my Mac decides, and two nodes on their own networks act — a cat-treat dispenser in the next room and a device waiting in a park. (Recorded in September 2026, on a bare breadboard: before the body, and before the second mind. The one answering here was the only one, and it was called daijin.)

### How is this different from Siri?

daijin is not "a better Siri." It's a **different kind of thing**.

- **The brain is an agent that reasons and acts, not a command matcher.** Siri pattern-matches fixed commands. daijin's brain is Claude — it holds a real conversation and *acts* on my scripts, MQTT devices, and data through shell access on the machine it runs on.
- **I own it and I can rewire it.** Personality, prompts, and the set of allowed actions are mine to define. Closed assistants (Siri, Alexa, even ChatGPT voice) can't give you an agent that *works inside your own infrastructure*.
- **It's a separate being, not an app on my phone.** Something you place on a desk or carry around. A relationship, not a tool.

→ daijin's differentiation is **ownership + agency**: a fully-owned, open-ended agent device embedded in the systems of my life.

### Architecture (portable — works even when you take it outside)

```mermaid
flowchart LR
    subgraph device["ESP32-S3 device (ears + mouth)"]
        MIC["INMP441 mic<br/>(tap-toggle record)"]
        SPK["Speaker + I2S amp<br/>(jitter ring buffer)"]
        EYES["OLED eyes<br/>(round: Aster · square: Daijin)"]
    end

    BROKER{{"Mosquitto<br/>MQTT / TLS, one login per device<br/>(the device connects outbound)"}}

    subgraph brain["Brain: Linux server (or a Mac)"]
        STT["whisper.cpp server / Groq Whisper API<br/>(STT, Korean)"]
        AGENT["Claude, streaming<br/>Daijin by default<br/>Aster when switched to"]
        TTS["Supertonic (on-device) / Edge / ElevenLabs<br/>(sentence by sentence)"]
        SELF[("self layer<br/>episodes · rebuff ledger<br/>drives · memories · persona")]
        STT --> AGENT --> TTS
        SELF -. "current state" .-> AGENT
    end

    MIC -- "PCM chunks<br/>daijin/audio/in" --> BROKER
    BROKER --> STT
    TTS -- "ADPCM chunks<br/>daijin/audio/out" --> BROKER
    BROKER --> SPK
    BROKER -. "mood, who is answering" .-> EYES

    AGENT -. "Daijin controls" .-> HOME["Home LEDs / devices"]
```

- **They meet at a broker on the internet** → the device works on any network: home WiFi or a phone hotspot on LTE, always connecting outbound. The broker is Mosquitto with TLS on the same small VPS as the brain (`voice/mosquitto/`); any TLS broker works, and the repo was first built against the free HiveMQ Cloud tier. The brain can also be a Mac at home that only goes outbound. See [Run the brain on a Linux server](#run-the-brain-on-a-linux-server-no-mac-needed).
- **Fully streaming reply pipeline**: Claude's answer is split into sentences *as it generates* → each sentence is synthesized and published immediately → the device starts speaking after the **first sentence**, not the full answer. Honest numbers, measured on the VPS over twenty turns in a row: from the transcript to the first sentence going out takes **1.2–3.6 s** for plain talk and **4–5 s** when the agent uses a tool; speech recognition adds about 0.3 s before that, and the recording and the playback come on top. (With the brain on a Mac and a new process per turn, a full round trip took 6–22 s.) This is a conversation, not real-time.
- **Audio protocol** ([docs/chunking-protocol.md](docs/chunking-protocol.md)): PCM 16 kHz/16-bit mono, chunked over MQTT with a 4-byte header `[clipId][seq:2][flags]`. **Both directions are IMA ADPCM-compressed 4:1** — the ~19KB/s bandwidth ceiling applies to the ESP32's send buffer too, so raw 32KB/s PCM can't keep up in either direction. Downstream plays through a jitter ring buffer; upstream is drained by a dedicated capture task so a blocking TLS publish never drops samples.
- The brain = `claude` (it's an agent, so it controls the home's LEDs and devices by voice) with a **pinned session** per mind for cross-conversation memory. **Security trade-off, stated plainly**: Daijin, the assistant, runs with broad tool access (shell, file read/write, web search/fetch) so it can genuinely act on its machine, while Aster gets web search and page reading only. The split is made by the tool list each process is started with, not by asking it to behave. It still means the **MQTT broker credential *is* the security boundary**: anyone who can publish to the audio topic can say "Daijin, …" and drive the assistant. Mitigations in place: in talk mode a voice that does not match the enrolled one cannot call the assistant (pressing the button can), TLS to the broker with certificate verification on every side (the firmware keeps verifying even when NTP is blocked), credentials kept only in gitignored files, the brain makes outbound connections only, and the system prompt requires spoken confirmation before destructive actions (a soft guard, not a hard one). The broker enforces the rest: the brain, the device and the nodes each have their own login, and the ACL (`voice/mosquitto/daijin.acl`) names each topic: a node's login can write its own status, state and events and read its own commands, nothing else. So a node left in a park cannot publish to `daijin/ask` or the audio topic, cannot command another node, and cannot invent a topic whose name the agent would read: [docs/broker-credentials.md](docs/broker-credentials.md).

#### Why ADPCM? (a physics lesson)

The broker lives in the EU (first HiveMQ's free tier, now a VPS in Germany): ~300 ms RTT from Korea. The ESP32's lwIP TCP receive window is ~5.7 KB and fixed. Max throughput = window ÷ RTT ≈ **19 KB/s** — physically below the 32 KB/s that raw PCM playback needs. No amount of code fixes that; compressing to 8 KB/s does. (Measured downstream: 10–11 KB/s through HiveMQ, about 14 KB/s once the broker moved onto the brain's own server.)

### Extensibility — bolting on other agents (open by design)

daijin **separates the "ears + mouth" (device) from the "brain" (agent) over MQTT topics**. So the brain is swappable, and daijin itself can be used as the *voice I/O device for any agent*.

- **Swap the brain**: anything in place of `claude -p` — OpenAI, Gemini, a local LLM (EXAONE), the Claude Agent SDK, etc. STT/TTS and the device stay the same.
- **Generic voice I/O**: subscribe/publish just the `daijin/text/in` (what I say) and `daijin/text/out` (the reply) topics, and any agent can use daijin as its ears and mouth (daijin handles audio, STT, TTS).
- **Multi-agent routing**: dispatch by transcribed intent to a home-control agent / coding agent / chit-chat agent.
- **MCP integration**: expose daijin's actions (speaking, device control) as MCP tools, or have the brain wire up multiple MCP servers to extend its abilities modularly.

> The topic contract (`daijin/audio/*`, `daijin/text/*`) already acts as the interface, so swapping the brain or attaching an external agent is just *one adapter layer*. (Current brain = Claude; the extensions are roadmap.)

### Thinking without outside services

The goal is that daijin keeps talking even if every outside AI service is gone. Each piece now has a way to run at home:

- **Thinking engines are swappable.** `BRAIN_ENGINE=claude` (default), `local` (any OpenAI-compatible endpoint: Ollama, llama.cpp, LM Studio, vLLM), or an order such as `claude,local`, which falls back to the local model when Claude gives no answer. The local engine gets three tools only (node command, fleet status, device status), invented commands are refused, and a reply that claims an action no command carried out is replaced with the truth. Its conversation memory comes from the self layer instead of a model session.
- **Some answers need no model.** Clear short commands ("레드 모터 돌려 줘") and time, date and weekday questions are answered by rules in about 2 seconds (`fastpath.py`). A 4B model got the weekday wrong one time in three; the clock does not.
- **Ears and voice at home.** A whisper.cpp server for speech recognition, Supertonic for speech, both on the CPU or GPU of the machine running them.
- **A home broker when the internet is gone.** With `MQTT_LOCAL_HOST` in the firmware secrets (a `.local` name is looked up with mDNS), the device and nodes move to a mosquitto on the home WiFi after three failed cloud connects or when there is no clock to check certificates, log in there as themselves under the same ACL, and try the cloud again every five minutes.
- **Offline mode.** `voice/offline-mode.sh start` runs the whole brain on one Mac with all of the above. Measured on an M1 Pro with qwen3.5:4b: rule answers 2-3 s, conversation 9-17 s. `sync` copies the server's self layer here first and `push` merges what was said offline back into it afterwards, so nothing said during an outage is forgotten.
- **A home helper for the server.** `voice/mac-helper.sh` keeps whisper running on a Mac and exposes it and Ollama to the server over Tailscale only, so the server falls back to the Mac's model when Claude fails.

The local model is clearly weaker than Claude: it misplaces dates, cannot search the web, and rarely draws memories out of a day in reflection. It is a floor to stand on, not a replacement yet.

### Status

- **Phase 2 shipped** — the device itself listens and speaks: tap the button to record, tap again to send; the reply streams back and plays with **zero underruns**, at home or on a phone hotspot outside.
- **Voice**: **Supertonic** (`TTS_ENGINE=supertonic`) speaks Korean on the CPU with no network, about 0.2× real time even on a 2-vCPU VPS; **Edge TTS** (free neural voice) and a custom **ElevenLabs** voice remain, and the engines fall through to one another.
- **Asleep by default, awake at a tap** (since 2026-12-22; before that it listened all the time, and a room's noise made hundreds of clips a day): the body starts in standby, deaf, with its screen off and a dim green LED. A tap on the button wakes it: a rising two-note tone, eyes on, purple LED, and the conversation goes on without the button (a clip whenever it hears speech, a turn ends after 0.8 s of quiet; until it hears speech nothing leaves the device). Another tap puts it back to sleep. A tap while it is speaking only cuts the speech off. Holding the button for a second records one line without waking it.
- **Recording** ends by itself 1.5 s after the speaker goes quiet (energy VAD on the device, tuned on real conversations: thinking pauses up to 1.4 s no longer cut a sentence), or with a second tap.
- **Body**: a 3D-printed egg, 223 mm tall, that holds everything: power bank in the base, the breadboard standing on a frame, mic and speaker behind the front wall, the eyes behind a bezel, a button on the crown. It charges through a hole in the back with the shell closed. See [Hardware](#hardware).
- **Ops**: the brain warns 30 days before its subscription token expires, and once a day a Mac pulls its secrets, session, database and Claude transcripts, encrypted (`voice/backup.sh`, whose header says how to restore onto a new server).
- **Own broker and over-the-air updates**: Mosquitto on the brain's VPS with a Let's Encrypt certificate and a login per device. Every board updates without a cable: `bash sketches/ota.sh dev2` builds, uploads the image to the server, tells the board, and waits until it reports the new version (about 70 s). The board checks the SHA-256 before switching, so a broken download leaves the old firmware running; images are accepted only from the project's own server, and a new image that cannot reach the broker within five minutes rolls back to the previous one (tried on the device with a build that never connects).
- **One brain process, many turns**: claude stays up between turns (stream-json in and out) instead of starting fresh each time, which alone cost about three seconds before the first word; the per-turn state block now travels with the turn. `BRAIN_RESIDENT=0` goes back to a process per turn.
- **Local thinking and offline mode** working end to end; the firmware falls back to a home broker (checked on the device and both nodes with a test build that treats the cloud as down).
- **Device UX**: ready chirp through the speaker, dim-green idle LED, status colors for record/upload/play (LTE connects can take 30+ seconds — sound beats a blinking LED).
- Earlier milestones: HTTP LAN control → MQTT LAN → HiveMQ Cloud portable control (verified from a phone on LTE) → cloud voice round-trip with a fake device → brain on a VPS → the broker on that VPS.

### Hardware

- **Board**: ESP32-S3-WROOM (Freenove FNK0082 kit) on the GPIO extension board + breadboard
- **Mic**: INMP441 I2S MEMS (WS=1, SCK=2, SD=42, L/R→GND) — must be read as **32-bit I2S frames**, top 16 bits used
- **Speaker**: 8Ω 2W through the kit's Audio Converter & Amplifier module (PCM5102 DAC: BCK=14, LCK=12, DIN=13, SCK unconnected)
- **Eyes**: SSD1306 128×64 I2C OLED (SDA=8, SCL=9, address 0x3C)
- **Button**: a 12 mm tactile switch between GPIO 0 (the BOOT pin) and GND, so it does exactly what BOOT did on the bare board
- **Power**: a plain power bank (70 × 105 × 20 mm) in the base, charged through the back; it's a take-it-with-you device
- **Body**: PLA, seven printed pieces. A base with the power bank and four screw posts; a frame that bridges the bank and carries the breadboard upright; a lower and an upper shell (150 mm across, 223 mm tall together) joined by four M3 screws at the seam; a bezel that holds the OLED; and a button cap over a switch plate in the crown, where the jumper wires' own sockets take the switch legs with no soldering. A piece of hot-glue stick carries the board's status LED to a small window in the chest. Modelled in Python with manifold3d.

---

## Aster: the one who lives in it

Say anything without a name in front and Aster answers. Aster is not a better assistant. It is an attempt at someone: where a design choice splits, the side that lives through things, recalls them and forgets them the way a person does wins over the side that is more accurate or more capable.

### Two minds, one body

The first daijin was an assistant that did what it was told. Somewhere along the way the same seat was being built into something that puts its own wishes first. Both can judge, but they are not the same someone, so on 2026-11-23 they were split, and the body stayed one.

| | Aster | Daijin |
|---|---|---|
| When | every line after "아스타로 바꿔 줘" (switch to Aster), until "다이진으로 바꿔 줘" or until the body goes back to sleep. Also when Aster spoke first and you answer within five minutes | by default: whatever you say once the body is awake (`DEFAULT_MIND=aster` in the secrets file gives the earlier arrangement, where Aster is the default and Daijin comes by name) |
| Tools | web search and page reading | shell, files, web, home nodes |
| A self | memories, mood, speaking first, time alone, nightly reflection | none: body readings and the node table only |
| Eyes | round: they stay in place, blink and carry the mood in their shape | squares of the same size in the same place, with no mood and no blinking; while it works, a row of squares flows sideways like a loading bar |
| Sound | | two short notes before it speaks |

Authority runs opposite to autonomy, and it is enforced by the tool list each process is started with rather than by asking. Aster knows the assistant is there and that the home is not in its hands; a line said to the assistant is not heard by Aster. See [docs/design-two-minds.md](docs/design-two-minds.md) and [docs/design-memory.md](docs/design-memory.md).

### A self outside the model

Where does Aster's "self" live? Not in the model. It lives next to the brain, in code and a SQLite file, so the model that turns it into words can be Claude today and a local model later without Aster becoming someone else. All of this section belongs to Aster; Daijin, the assistant, has none of it and is handed the body readings and the node table only. Design: [docs/design-self-layer.md](docs/design-self-layer.md).

- **A body, wired to behaviour.** The device and nodes already report temperature, signal and outages. `initiative.py` turns them into drives (*contact*: hours since the last conversation; *node loss*: how long a node has been gone; *body*: heat and weak signal) and, when one rises far enough, Aster speaks first. A node the person has twice said is off on purpose (or once, with "원래 꺼 둬") becomes a node that is *usually off*: it is no longer asked about, even after it has been plugged in and unplugged again, until the person says "꺼지면 알려 줘".
- **The other person's business.** Those three drives are all about Aster itself, so the line it offered was always the same. A fourth, *followup*, comes from threads the nightly reflection keeps: things the person was waiting on or meant to do, and things Aster said it would do. When one is due Aster is handed what was said, and what to ask and how is its own call. A thread is raised at most twice and let go after three weeks; topics reflection marks sensitive are not brought up out loud by default.
- **A mood with reasons.** `mood.py` computes two numbers from values that already exist: brightness from how its proactive lines were received and how much the person talked (fading by half every eight hours), energy from the hour and the board's heat. They give one face and the reasons in words, so "기분 어때?" has a true answer. The mood rides in the state block and goes to the device's idle eyes. A low mood is not hidden; whether and how to show it is Aster's call, and inventing one is ruled out.
- **Time of its own.** Twice a day, when nobody is talking, `solo.py` gives Aster a turn nobody asked for: look something up, turn a past conversation over, or do nothing. What it did is kept, so "I read about that earlier" is true when it says it; what it learns about itself is kept as self memories, apart from memories of the person. That turn has web search and page reading only, no shell or files.
- **An admissibility filter before speaking.** Quiet hours, a daily budget, a per-drive interval that doubles after each refusal, hours to avoid, and never in the middle of a conversation. Every time it stays quiet, the reason is logged.
- **A rebuff ledger.** Asking wrong is the default (a mother and infant are out of sync over 70% of the time; repair is what matters), so the ledger records what happened *after* Aster spoke first: engaged, a short acknowledgement, refused with a reason, told to stop, or no answer. Each outcome changes that drive's policy, and after a refusal the next line opens with an explanation or a promise — never a denial.
- **A current-state block.** Every turn Aster is handed its body readings, how its last proactive lines went, its top memories and its persona, so it answers "아까 나한테 뭐 물어봤어?" without calling a tool. Which nodes are up goes to Daijin instead, who answers "블루 켜져 있어?" the same way.
- **Nights.** `reflect.py` looks back over the day in a fresh session: it writes memories (superseding, never deleting), corrects the ledger, fills a "wanted to ask less" column, and may propose a persona rewrite. Only a person can approve that, with `persona.py`.

### Status

- **Self layer** running: drives, the rebuff ledger, nightly reflection, follow-ups, mood and time alone; see above.
- **Seeing, one picture at a time**: `bash voice/show.sh photo.jpg "words"` shows Aster a picture with a few words, and it answers aloud. It has no camera and is told so: the picture is shrunk, stripped of its metadata, put on the machine that runs the brain and handed to the model with that turn. The fallback engine cannot see and says so. An eye of its own is being added: a small camera board in the forehead (`sketches/16-eye`, a Seeed XIAO ESP32S3 Sense on its own broker login) that takes one frame when Aster is spoken to. It is off until the board is in (`EYE=1`), and "눈 감아" shuts it.
- **Face**: two eyes on the OLED. They stay in place and only their shape changes, since the window of the body is small. Aster's (RoboEyes) are round: they blink when idle, grow when listening, narrow to a dash while the clip is sent, rise a little and narrow while thinking, smile while speaking, blink twice when it could not make out what was said, and carry its mood (a lowered lid when low, drooping lids when tired, closed when asleep). While the mood is asleep the screen switches off after ten seconds, so the panel does not wear out in a body that is always powered; any change of face brings it back.

---

## Layout

```
sketches/   ESP32 firmware (arduino-cli)
  01~06               learning sketches (LED/WiFi/servo/sensor)
  10-remote-led       HTTP remote LED (early)
  11-mqtt-led         LAN MQTT
  12*-funnel          Tailscale Funnel attempt (unstable for portable use — kept as a record)
  13-cloud-led        HiveMQ Cloud (portable ✅)
  14-daijin           the daijin device: mic → broker → speaker, eyes for both minds ✅
  15-home-node        home fleet node: one firmware per NODE_NAME — retained heartbeat, MQTT LWT, servo/relay/stepper/DHT/PIR switches
                      (both: broker_choice.h falls back to a home broker when the internet is out of reach; ota.h takes ota:<url>:<sha256>)
  flash-node.sh       build and USB-flash a node with its flags from voice/nodes.json
  ota.sh              update any board over the air: build → upload to the server → command → wait for the new fw
  test-mic            mic verification (record → HTTP → whisper)
  test-speaker        speaker verification (I2S tone melody)
  mic-diag            auto-sweeps every pin/slot combo to find I2S wiring empirically
voice/      daijin
  daijin_mqtt.py      brain: MQTT client (STT → thinking engine → streaming TTS → ADPCM chunks) — runs on macOS or Linux
  audio_codec.py      IMA ADPCM encoder/decoder (the pair of the firmware's) and WAV helpers
  local_mind.py       the local thinking engine: any OpenAI-compatible endpoint, three tools, guards against claimed actions
  fastpath.py         rules for clear commands and clock questions, no model
  ollama/             Modelfile for the local model with a context large enough for daijin
  daijin_common.py    shared by the brain, the fleet watcher and the tools: secrets, local hooks, broker client
  nodes.json          the home nodes in one place: id, number, spoken name, LED colour, firmware flags
  nodes.py            reads that table: names and aliases, finding node names in text, firmware flags for flash-node.sh
  fleet_watch.py      says so when a node goes off or comes back (not for a node that is usually off); fleet_status.py renders fleet.sh
  nodectl.py          node/device control on one broker connection; dev.sh, fleet.sh, status.sh, say.sh wrap it
  selfdb.py           the self outside the model: episodes, the rebuff ledger, drives, policy, memories, persona versions (SQLite)
  initiative.py       drives → admissibility filter → proactive speech; the ledger on the bus (INITIATIVE_DRY_RUN=1 plans without speaking)
  ledger_rules.py     reply classes, quiet hours, back-off, repair lines
  reflect.py          nightly look back: memories, relabels, threads to follow up, persona proposal
  mood.py             the day as a mood: two numbers from the ledger, the talk, the hour and the heat, with reasons
  solo.py             time alone twice a day: a turn nobody asked for, web only; notes, self memories, things to tell
  persona.py          show / approve / reject persona proposals; export, import, seed
  replay_journal.py   load past brain logs from journald into the self layer
  broker.sh           broker arguments and CA bundle for console.sh (Mac/Linux)
  dev.sh              command a home node and verify this command's ack
  fleet.sh            fleet status: ONLINE / STALE(heartbeat gap) / OFFLINE(broker LWT)
  say.sh              proactive speech: daijin/say (verbatim) · daijin/ask (agent composes)
  install-agents.sh   macOS: register brain + fleet watcher as LaunchAgents
  install-services.sh Linux: register them as systemd user services (systemd/*.service)
  mosquitto/          the broker: config, per-login ACL, install.sh (Mosquitto + Let's Encrypt + three logins); home.acl for a home broker
  ota/                install-server.sh: nginx on the broker's certificate serving firmware images for ota.sh
  backup.sh           nightly from a Mac: pull the server's secrets, session, database and Claude transcripts, encrypted
  offline-mode.sh     run everything on this machine with no outside services (home broker, local model, whisper.cpp, Supertonic); sync/push the self layer with the server
  selfdb_merge.py     merge what was said offline back into the server's self-layer database
  vad_lab.py          record what the device sends and replay its end-of-speech rule over the clips (how the thresholds were set)
  mac-helper.sh       keep whisper.cpp running on a Mac and expose it and Ollama to the server over Tailscale only
  test_device.py      device stand-in: sends a question as ADPCM chunks, decodes the reply (`--say "..."` needs no recording)
  mic_test_server.py  HTTP endpoint for mic verification
  tests/              unit tests (ADPCM pair, clip reassembly, session handling, TTS/STT engines, node table, node commands, the self layer with follow-ups, mood and time alone, the local engine, the resident brain process, token expiry, the broker ACLs against the node table, firmware headers shared between sketches) — run `python3 -m unittest discover -s voice/tests`; stdlib only, no network or hardware
docs/       start at docs/README.md: current documents (audio protocol, self layer, broker and OTA) and kept plans
```

## Stack

ESP32-S3 · Arduino (arduino-cli) · MQTT (Mosquitto, TLS/Let's Encrypt, per-login ACL) · Groq Whisper API or whisper.cpp (STT, Korean) ·
Claude CLI (agent brain, stream-json) · Supertonic / Edge TTS / ElevenLabs / macOS TTS · IMA ADPCM · HTTPS OTA · launchd / systemd

## Run it yourself

Everything here runs on a brain machine (a Mac, or a Linux server — see the next section) plus one or more ESP32-S3 boards. Clone anywhere; paths are derived from the repo location.

**Mac prerequisites**

- [Claude Code](https://claude.com/claude-code) CLI, logged in (`claude` on PATH or in `~/.local/bin`)
- `brew install whisper-cpp mosquitto arduino-cli` — whisper for STT, mosquitto for the `mosquitto_pub`/`mosquitto_sub` helpers, arduino-cli for flashing
- `pip3 install paho-mqtt edge-tts`
- whisper model: download `ggml-large-v3-turbo-q5_0.bin` into `voice/models/`
- An MQTT broker with TLS that the device can reach from anywhere. Either your own: `sudo MQTT_DOMAIN=<name> bash voice/mosquitto/install.sh` on the server (needs a DNS name pointing at it and ports 80/8883 open), or a hosted one — the free HiveMQ Cloud tier is what this repo was first built against.

**Secrets (gitignored)**

```
cp secrets.local.example secrets.local.txt          # broker, TTS engine, model
cp sketches/secrets.h.example sketches/14-daijin/secrets.h
cp sketches/secrets.h.example sketches/15-home-node/secrets.h
```
Fill in the broker credentials and your WiFi networks. `ca_cert.h` (Let's Encrypt root) is committed; nothing else needs a certificate.

**Firmware**

```
arduino-cli lib install "PubSubClient" "WiFiManager" "ESP32Servo" "Adafruit SSD1306" "Stepper" "DHT sensor library" "FluxGarage RoboEyes"
cd sketches
arduino-cli compile --fqbn esp32:esp32:esp32s3 --board-options CDCOnBoot=cdc,PSRAM=opi 14-daijin && \
arduino-cli upload  --fqbn esp32:esp32:esp32s3 --board-options CDCOnBoot=cdc,PSRAM=opi -p /dev/cu.usbmodemXXXX 14-daijin
bash flash-node.sh dev1 /dev/cu.usbserial-XXXX   # home node: servo + buzzer + relay
bash flash-node.sh dev2 /dev/cu.usbserial-XXXX   # home node: stepper + buzzer
```
Wiring for the device (mic, amp, OLED) is in [Hardware](#hardware); node pins are at the top of `15-home-node.ino`.

After that first cable flash, boards update over the air. Once on the server: `sudo MQTT_DOMAIN=<name> bash voice/ota/install-server.sh` (serves firmware images on 443 under a random path, so 443 must be open; put the token it prints into `FW_TOKEN` in `secrets.local.txt`). Then from the Mac:

```
bash sketches/ota.sh daijin      # or dev1 / dev2: build, upload, command, wait for the new fw (~70 s)
```

**Brain**

```
python3 -u voice/daijin_mqtt.py        # foreground, logs to stdout
bash voice/install-agents.sh           # or: register brain + fleet watcher as LaunchAgents (auto-start, auto-restart)
```
Then tap BOOT on the device to wake it and talk. `bash voice/console.sh` shows every transcript, reply, and node command live; `bash voice/fleet.sh` lists node status; `bash voice/dev.sh red motor` drives a node by hand (nodes are called red and blue; they light up in their colour).

**Optional: a home broker for when the internet is gone.** Run mosquitto on a machine in the house with the same three logins as the main broker and `acl_file` pointing at `voice/mosquitto/home.acl`, and put its name in the boards' `secrets.h` (`MQTT_LOCAL_HOST`). Boards fall back to it after three failed connects, log in as themselves, and go back to the main broker every five minutes. Do not bridge it to the main broker: a bridge carries the brain's login.

### Run the brain on a Linux server (no Mac needed)

The brain is the only piece that ran on the Mac, and nothing in it needs macOS. Put it on an always-on Linux box — a €5 VPS, a Raspberry Pi, an old laptop — and the Mac can sleep or leave the house. What changes:

| On the Mac | On Linux |
|---|---|
| whisper.cpp on the GPU (~2 s per clip) | **Groq Whisper API** (`STT_ENGINE=groq`): the same `whisper-large-v3-turbo` model, same vocabulary prompt, free tier covers home use. Local whisper.cpp still works as the fallback if you download the model, but on a 2-vCPU VPS it takes tens of seconds per clip. |
| `claude` logged in via browser | `claude setup-token` on your Mac → paste into `CLAUDE_CODE_OAUTH_TOKEN` in `secrets.local.txt` (1-year subscription token; Pro/Max). |
| `afconvert`, `say` | `ffmpeg`, and `pip install supertonic` for on-device Korean speech (`TTS_ENGINE=supertonic`). |
| LaunchAgent | systemd user service (`install-services.sh`) |
| The agent's shell is your Mac | The agent's shell is the server. Home nodes are still driven over MQTT, so `dev.sh`/`fleet.sh` work unchanged; anything that needed *the Mac itself* (its files, its apps) does not. |

Conversation memory (the pinned Claude session) lives on the machine that runs the brain, so a new machine starts with a blank memory unless you restore it: `voice/backup.sh` on a Mac keeps a daily encrypted copy of the session, the transcripts and the self-layer database.

```bash
# Debian/Ubuntu
sudo apt install ffmpeg mosquitto-clients python3-pip git
pip3 install paho-mqtt edge-tts          # or: pip3 install --break-system-packages …, or use a venv
curl -fsSL https://claude.ai/install.sh | bash      # Claude Code CLI → ~/.local/bin/claude

git clone https://github.com/nonasking/daijin.git && cd daijin
cp secrets.local.example secrets.local.txt     # broker creds + GROQ_API_KEY + CLAUDE_CODE_OAUTH_TOKEN (from `claude setup-token` on the Mac)
python3 -u voice/daijin_mqtt.py                # foreground first: tap BOOT, talk, watch the log
bash voice/install-services.sh                 # then register brain, fleet watcher, initiative, the 03:30 reflect timer and the solo timer as systemd user services
python3 voice/persona.py seed                  # first persona version from voice/props.txt; later: persona.py show / approve <id>
journalctl --user -u daijin-brain -f           # the services log to journald
python3 voice/test_device.py --say "지금 몇 시야?"   # no device at hand: a stand-in sends the question and saves the spoken reply
```

Run only one brain at a time against a broker: two subscribers on `daijin/audio/in` would both answer. Stop the Mac's LaunchAgent (`bash voice/install-agents.sh remove`) once the server is up.

Put the broker on the same server (`voice/mosquitto/install.sh`) and the brain talks to it on `127.0.0.1:1883`: one hop fewer on every turn. Moving later to a home server is the same two installs.

## License

Apache 2.0. See `LICENSE` and `NOTICE`.

## Key lessons

- ESP32 is **2.4GHz WiFi only**, and the USB connection must be a **data cable**; ESP32-S3 serial needs `CDCOnBoot=cdc`.
- The INMP441 speaks **24-bit-in-32-bit I2S frames** — reading 16-bit frames yields full-scale white noise (`k×512+1` patterns).
- Press-fit header pins are not connections. **Solder them** — and check for solder bridges (a VDD–GND bridge shorts the whole board: "plug GND anywhere and the lights die").
- Breadboard power rails are dead plastic unless something actually feeds them.
- When wiring is uncertain, **don't stare at photos — sweep**: firmware that tries every pin permutation and reports signal levels found our miswiring in one pass (`mic-diag`).
- MQTT **QoS1 gates every message on a broker round-trip** — for real-time audio use QoS0 and let TCP stream.
- `WiFi.setSleep(false)` — or the ESP32's receive throughput silently collapses to ~12 KB/s.
- Bandwidth-delay product is real: far broker × tiny TCP window = a hard throughput ceiling. Compress, or move the broker closer.
- For latency, **stream sentences, not essays**: the user hears the first sentence while the rest is still being thought.
- **Name nodes by sound, not by number.** Measured with whisper large-v3-turbo on the same 144 synthetic utterances (pink noise at ∞/20/10/5 dB): IMA ADPCM 4:1 costs about 1 CER point over raw PCM, mostly smeared consonants; with a vocabulary prompt about half that. The node names mattered more than the codec: 일 번 / 이 번 ("one"/"two") differ by one final consonant and were confused 4/16 times even from raw PCM, while red / blue were 0/16. Nodes are now called by colour and light up in it.
- ESP32-S3 TLS needs **the right time** to verify certificates, and LTE carriers often block NTP. Falling back to *no verification* hands the broker password to anyone on the same network; fall back to the `Date` header of a plain HTTP response instead (`tls_time.h`).
- For a portable backend, a **broker on the internet** (hosted, or your own on a VPS) beats a **home Mac + tunnel (unstable)**.
- **Over-the-air updates should be boring to fail.** Write the new image to the other slot, hash it while it streams, and switch only if the hash matches the one that came over the authenticated channel. The first real failure (a download cut off at 737 KB of 1.2 MB) left the old firmware running and the board said why once it was back.
- **Measure the assembled stack before printing the shell around it.** The frame was drawn standing on four posts; in the real base it rests on the power bank, 5 mm higher, and the breadboard reached the roof. The upper shell was stretched 8 mm above the seam, so the printed lower half still fit, and printed again.
- **A jumper wire's housing is 3.0 mm square, not the 2.54 mm of its pitch.** A 2.9 mm socket drawn from the pitch did not take it.
- **An install script that makes a password must print it the moment it makes it.** Ours held three until the end, a later step failed, and only the hashes were left.

---
*Built with [Claude Code](https://claude.com/claude-code).*
