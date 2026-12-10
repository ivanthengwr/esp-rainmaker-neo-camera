# Giving the camera an AI agent

The image analyzer (shutter button on the Analyzer screen) and the one-line descriptions on
face or gesture alerts are produced by an agent on **ESP Private Agents**. The camera calls
the agents gateway as a user of that service. This repository contains no agent id and no
token: you bring your own, and store them on the camera.

Everything else on the camera works without this.

## What the camera needs

| Item | Where it comes from | Where it is kept |
| --- | --- | --- |
| Gateway host | The API host of the agents deployment your account is on. The firmware default is Espressif's hosted service, `api.agents.esp-private-agents.com` | Firmware default `CONFIG_RMAKER_AGENT_HOST`, or NVS (`agent-token host`) |
| Agent id | The agent you want the camera to talk to | NVS (`agent-token id`), or `CONFIG_RMAKER_AGENT_ID` |
| Refresh token | Your agents account | NVS (`agent-token begin/add/end`) |

The camera exchanges the refresh token for a short-lived access token
(`POST https://<host>/user/auth/tokens`), uploads the picture through a pre-signed URL, and
talks to the agent over a WebSocket (`wss://<host>/user/agents/<agent id>/ws`).

## Steps

1. Sign in to the agents dashboard, <https://dashboard.agents.esp-private-agents.com/>, with an
   ESP RainMaker account (you can create one on the sign-in page), and create an agent that
   accepts images. Give it instructions suited to a camera, for example "Describe what the
   camera sees in one sentence."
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

- **Use an account made for the camera.** The token is stored in NVS without encryption and
  anyone with the board can read it out. Every camera that shares a token acts as the same
  user and shares its quota. Enable flash encryption or NVS encryption on a camera that
  leaves your hands.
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
  return to the firmware's values. The settings survive a Wi-Fi reset and a factory reset.
