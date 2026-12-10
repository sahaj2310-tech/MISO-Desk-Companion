"""
Connect MISO's alerts to Telegram (run once):   python tools/telegram_setup.py

1. In Telegram, open @BotFather, send /newbot, pick a name -> BotFather gives a token (123456:ABC...).
2. Run this script and paste the token when asked (it is hidden while you type, and never printed).
3. Open your new bot in Telegram and press START (or send it any message): the script finds your chat id.
4. The script writes MISO_TELEGRAM_TOKEN + MISO_TELEGRAM_CHAT into miso_bot/secrets.h (git-ignored) and into your Windows user environment (for the laptop hub), then sends a test message.
5. Re-upload the firmware (it reads the token at build time); MISO then sends "MISO is online" + every alert itself.
"""
import getpass
import re
import sys
import time
import winreg
from pathlib import Path

import requests

SECRETS = Path(__file__).resolve().parent.parent / "miso_bot" / "secrets.h"


def api(token: str, method: str, **params):
    r = requests.post(f"https://api.telegram.org/bot{token}/{method}", json=params, timeout=40)
    return r.json()


def main() -> None:
    if not SECRETS.exists():
        sys.exit(f"{SECRETS} not found (MISO's Wi-Fi settings file). Nothing changed.")
    token = getpass.getpass("Paste the bot token from @BotFather (hidden): ").strip()
    if not re.fullmatch(r"\d+:[A-Za-z0-9_-]{30,}", token):
        sys.exit("That doesn't look like a bot token (digits:letters). Nothing changed.")
    me = api(token, "getMe")
    if not me.get("ok"):
        sys.exit("Telegram refused that token. Nothing changed.")
    name = me["result"]["username"]
    print(f"Bot found: @{name}")
    print(f"Now open https://t.me/{name} in Telegram and press START (or send it 'hi'). Waiting up to 2 minutes...")
    chat, offset, until = None, 0, time.time() + 120
    while not chat and time.time() < until:
        up = api(token, "getUpdates", offset=offset, timeout=25)
        for u in up.get("result", []):
            offset = u["update_id"] + 1
            msg = u.get("message") or u.get("edited_message") or {}
            if msg.get("chat", {}).get("id"):
                chat = str(msg["chat"]["id"])
    if not chat:
        sys.exit("No message arrived. Run the script again and press START in the bot. Nothing changed.")
    print("Chat found.")

    text = SECRETS.read_text(encoding="utf-8")
    text = re.sub(r"^\s*#define\s+MISO_TELEGRAM_(TOKEN|CHAT)\b.*\n?", "", text, flags=re.M)
    if not text.endswith("\n"):
        text += "\n"
    text += f'#define MISO_TELEGRAM_TOKEN "{token}"\n#define MISO_TELEGRAM_CHAT "{chat}"\n'
    SECRETS.write_text(text, encoding="utf-8")
    with winreg.OpenKey(winreg.HKEY_CURRENT_USER, "Environment", 0, winreg.KEY_SET_VALUE) as k:
        winreg.SetValueEx(k, "MISO_TELEGRAM_TOKEN", 0, winreg.REG_SZ, token)
        winreg.SetValueEx(k, "MISO_TELEGRAM_CHAT", 0, winreg.REG_SZ, chat)
    ok = api(token, "sendMessage", chat_id=chat, text="\U0001F916 MISO alerts are connected. You'll get a message here when something needs attention.")
    print("Saved to miso_secrets.h and your user environment." + (" Test message sent." if ok.get("ok") else ""))
    print("Last step: re-upload MISO's firmware (and restart start_miso_app.cmd so the hub sees the new variables).")


if __name__ == "__main__":
    main()
