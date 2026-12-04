#!/usr/bin/env python3
"""Type replies to Claude from the PC keyboard while in the headset.

Run it in a terminal and keep that window focused. Each keystroke updates
./ge_typing, which the in-game panel shows live in its input box. Enter
appends the line to ./ge_reply (which Claude watches) and clears the box.
Backspace edits, Ctrl-U clears the line, Esc or Ctrl-C quits (the input box
disappears from the panel).
"""
import os, sys, termios, time, tty

HERE = os.path.dirname(os.path.abspath(__file__))
TYPING = os.path.join(HERE, "ge_typing")
REPLY = os.path.join(HERE, "ge_reply")


def write_typing(text):
    tmp = TYPING + ".tmp"
    with open(tmp, "w") as f:
        f.write(text)
    os.replace(tmp, TYPING)


def main():
    fd = sys.stdin.fileno()
    old = termios.tcgetattr(fd)
    line = ""
    write_typing("")
    print("Typing to the headset panel. Enter sends, Esc quits.\r")
    try:
        tty.setraw(fd)
        while True:
            ch = os.read(fd, 1)
            if not ch or ch in (b"\x03", b"\x1b"):  # Ctrl-C, Esc
                break
            if ch in (b"\r", b"\n"):
                if line.strip():
                    with open(REPLY, "a") as f:
                        f.write(time.strftime("%H:%M:%S ") + line + "\n")
                    sys.stdout.write("\r\nsent: " + line + "\r\n")
                line = ""
            elif ch in (b"\x7f", b"\x08"):
                line = line[:-1]
            elif ch == b"\x15":  # Ctrl-U
                line = ""
            elif 32 <= ch[0] < 127:
                line += ch.decode()
            else:
                continue
            sys.stdout.write("\r\x1b[K> " + line)
            sys.stdout.flush()
            write_typing(line)
    finally:
        termios.tcsetattr(fd, termios.TCSADRAIN, old)
        try:
            os.remove(TYPING)
        except FileNotFoundError:
            pass
        print()


if __name__ == "__main__":
    main()
