# mycord-client

A terminal-based chat client written in C for the **mycord** messaging protocol.

This project demonstrates low-level network programming concepts including TCP sockets, message framing, concurrent I/O, signal handling, and terminal UI design. It was originally developed for a systems programming course and later extended for personal experimentation and portfolio use.

A lightweight reference server (`server.py`) is included to allow local testing without needing an external server.

---

## Overview

`mycord-client` is a TCP-based chat client that communicates with a mycord-compatible server using a fixed-size binary protocol. The client supports both a traditional command-line interface (CLI) and an optional ANSI-based terminal UI (TUI) with scrollback and live redraw.

This project focuses on correctness, robustness, and clean systems-level design.

---

## Features

- TCP socket client implementing the mycord protocol
- Supported message types:
  - LOGIN
  - LOGOUT
  - MESSAGE_SEND
  - MESSAGE_RECV
  - SYSTEM
  - DISCONNECT
- Safe handling of partial socket reads and writes
- Graceful handling of:
  - server disconnects
  - EOF on stdin (Ctrl-D)
  - SIGINT / SIGTERM (Ctrl-C)
- Mention highlighting for `@username`
- Optional quiet mode to suppress alerts
- Client-side rate limiting
- Local message history (ring buffer)
- Local mute system (`/mute`, `/unmute`)
- Optional ANSI TUI mode featuring:
  - scrollback
  - live input redraw
  - terminal resize awareness
- Optional message logging to file

---

## Included Files

- `client.c`  
  Main client implementation (networking, CLI, and optional TUI)

- `server.py`  
  A simple reference server for local testing and development  
  (not intended for production use)

---

## Building

Compile with GCC:

    gcc -pthread -o client client.c

If your system requires POSIX extensions:

    gcc -std=c11 -O2 -Wall -Wextra -pedantic -D_POSIX_C_SOURCE=200809L -o client client.c

---

## Running the Client

Run with default settings (127.0.0.1:8080):

    ./client

Specify IP and port:

    ./client --ip 127.0.0.1 --port 8080

Resolve a domain name:

    ./client --domain example.com --port 8080

Enable quiet mode:

    ./client --quiet

Enable ANSI TUI mode:

    ./client --tui

Log messages to a file:

    ./client --log chat.log

Override detected username:

    ./client --nick MyUsername

---

## Running the Test Server

A simple reference server is included for local testing.

Start the server:

    python3 server.py

Then connect using:

    ./client --ip 127.0.0.1 --port 8080

The server supports basic message forwarding, system messages, and disconnect handling and is intended for development and debugging only.

---

## Runtime Commands

- `/help`              show available commands
- `/quit`              disconnect and exit
- `/list`              request connected users (`!list`)
- `/serverhelp`        request server commands (`!help`)
- `/disconnect`        ask server to disconnect you
- `/quiet on|off`      toggle local mention alerts
- `/me ACTION`         send an action-style message
- `/history [n]`       show recent message history
- `/mute USER`         mute a user locally
- `/unmute USER`       unmute a user
- `/mutelist`          show muted users

---

## Technical Notes

- Messages use a fixed-size packed struct to match the mycord protocol
- Integer fields are converted using network byte order (`htonl` / `ntohl`)
- Socket reads and writes loop until completion to avoid short I/O
- A read returning `0` is treated as a clean server disconnect
- The client exits cleanly on EOF, SIGINT, or SIGTERM
- The client is designed to never crash on malformed or partial input

---

## License

This project is licensed under the MIT License.
