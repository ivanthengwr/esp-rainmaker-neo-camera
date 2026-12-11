# Giving the camera an AI agent

The image analyzer (shutter button on the Analyzer screen) and the one-line descriptions on
face or gesture alerts are produced by an agent on **ESP Private Agents**. The camera calls
the agents gateway as a user of that service. This repository contains no agent id and no
token: the camera gets them from the phone app when you pick an agent there, or from its
console.

Everything else on the camera works without this.

## The agent

Sign in to the agents dashboard, <https://dashboard.agents.esp-private-agents.com/agents>, with
an ESP RainMaker account (a classic ESP RainMaker account; you can create one on the sign-in
page), and create an agent that accepts images.

[`image-analyzer-agent.json`](image-analyzer-agent.json) is the configuration of the agent this
camera was developed with. Create yours with the same settings:

| Setting | Value |
| --- | --- |
| Name | Image Analyzer |
| Text model | `global.anthropic.claude-haiku-4-5-20251001-v1:0` |
| Speech model | `amazon.nova-2-sonic-v1:0` |
| System prompt | the `systemPrompt` text of the file (two short spoken sentences, 25 words at most) |
| Public access | off |
| Streaming | on |
| Thinking budget | 0 |

The short answer matters: it is shown on a small LCD and read aloud. A fast model with
thinking off keeps the wait after the shutter short.

## From the app

1. Create the agent as above.
2. In the app, open the camera, and under **AI Vision** tap **AI agent**.
3. Tap **Sign in to ESP Private Agents** and sign in, in the browser page that opens, with the
   ESP RainMaker account that owns the agent. This is asked once per phone. An ESP RainMaker
   Neo account is not an agents account, which is why the app asks separately; an app built
   for classic ESP RainMaker uses its own sign-in and skips this step.
4. Pick an agent from the list (yours first, then the public ones).

The app then writes two things to the camera:

- the agents sign-in (a refresh token), to the write-only `Refresh Token` parameter of the
  node's `esp.service.agent-auth` service, the service Espressif's agent devices use;
- the agent's id, to the camera's `Agent ID` parameter.

The camera opens a session with the new agent a few seconds later; `agent-token status` on
the console shows what it holds. **Remove agent from this camera** in the same sheet clears
the agent id. Pick the agent again to give the camera a fresh token after one has lapsed.

The token travels the way any parameter does: over the local network when the phone is on
it, otherwise through the deployment's cloud. It is never reported back by the camera.

## From the console

For a camera without the app at hand, or an agents deployment other than the one your app
account is on.

### What the camera needs

| Item | Where it comes from | Where it is kept |
| --- | --- | --- |
| Gateway host | The API host of the agents deployment your account is on. The firmware default is Espressif's hosted service, `api.agents.esp-private-agents.com` | Firmware default `CONFIG_RMAKER_AGENT_HOST`, or NVS (`agent-token host`) |
| Agent id | The agent you want the camera to talk to | NVS (`agent-token id`), or `CONFIG_RMAKER_AGENT_ID` |
| Refresh token | Your agents account | NVS (`agent-token begin/add/end`) |

The camera exchanges the refresh token for a short-lived access token
(`POST https://<host>/user/auth/tokens`), uploads the picture through a pre-signed URL, and
talks to the agent over a WebSocket (`wss://<host>/user/agents/<agent id>/ws`).

### Steps

1. Create the agent as above.
2. Get the **agent id**: in the user dashboard (`/try`), the information button on the agent's
   card shows it with a copy button; an agent you own also has it in its share link,
   `.../try/agents/<agent id>`.
3. Get your **refresh token**: user dashboard, menu or avatar, **Profile**, **Copy Refresh
   Token**. Paste it into a file, `token.txt`.
4. Close `idf.py monitor` (the serial port is exclusive) and run, from
   `examples/standalone-neo` with the ESP-IDF Python environment:

   ```bash
   python tools/agent_token_set.py --port <port> --agent-id <agent id> token.txt
   python tools/agent_token_set.py --port <port> --status
   ```

   Add `--host <gateway host>` if your account is on a different agents deployment than the
   firmware's default. The tool sends the token in pieces, because the console line is 256
   bytes and the token is over 1 kB, and checks every reply.
5. Delete `token.txt`.
6. On the camera, open the Analyzer screen and press the shutter, or type `analyze` on the
   console. `agent-token status` shows what is stored.

By hand on the console: `agent-token id <agent id>`, then `agent-token begin`, one
`agent-token add <chunk>` per 180 characters of the token, then `agent-token end`.

## Things to know

- **The token is your sign-in.** It is stored in NVS without encryption, anyone with the
  board can read it out, and it is good for the whole ESP RainMaker account it belongs to,
  not only for agents. Picking an agent in the app stores the token of the account you
  signed in to ESP Private Agents with. Enable flash encryption or NVS encryption on a camera that leaves your
  hands, or set a token from an account made for the camera on the console instead. Every
  camera that shares a token acts as the same user and shares its quota.
- **The token expires.** The service calls it long-lived and publishes no lifetime; it also
  stops working when it is rotated. When it lapses the camera reports an authorisation failure
  on the next shot; store a new one.
- **The account is an ESP RainMaker account** on Espressif's hosted service. A self-hosted
  agents deployment has its own gateway host and its own accounts: set the host with
  `agent-token host`.
- **Signing the account out everywhere** invalidates the stored token.
- **A token is never built into this repository's images.** `CONFIG_RMAKER_AGENT_REFRESH_TOKEN`
  exists for a private demo image; a token set there can be read from the binary, and from the
  generated `sdkconfig`. Neither file should ever be shared.
- `agent-token clear` removes the token, `agent-token id clear` and `agent-token host clear`
  return to the firmware's values. The settings survive a Wi-Fi reset. A factory reset
  removes the token and the agent id, because the camera may be going to someone else; the
  gateway host stays.
