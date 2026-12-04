# Dbin: A secure, distributed, command-line-based file-sharing tool, made using C, for Linux.
---

[![CI](https://github.com/Parikshit8902/Dbin/actions/workflows/ci.yml/badge.svg?branch=current)](https://github.com/Parikshit8902/Dbin/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](https://opensource.org/licenses/MIT)

Dbin provides a lightweight way for users on a local Linux network to share files directly or store them on a central server. Designed entirely in C, it features distinct user roles, IP-based access control with a per-session token, and verified file transfers using a hybrid UDP/TCP approach: UDP for small control messages, TCP for files and requests. The entire tool is command-line driven.

* The Dbin system has three actors: a Super User, up to 50 Normal Users and a Central Repository.
* The **Super User** is the admin. It initialises the network by telling every node which addresses belong to it, can send files to Normal Users, store files on the Central Repository, see and clear everything stored there, and shut the whole system down.
* The **Normal Users** share files with each other and with the Super User, and can store their own files on the Central Repository.
* The **Central Repository** is the central storage unit. It uses an SQLite database to keep track of stored files. It receives files from both kinds of users and sends them back only to their owner. The Super User can see every stored file; a Normal User only sees their own. Only the Super User can clear the repository.

Abbreviations:
* **SU or su:** Super User
* **NU or nu:** Normal User
* **CR or cr:** Central Repository

> **Threat model.** Dbin is a demo for a trusted LAN. Only addresses in the Super User's IP table are served, roles are enforced by the receiving side, and every message carries a random session token, which stops stray and spoofed packets. Traffic is **not encrypted**, so anyone who can capture packets on the LAN can read the files and the token.

---

## Tools & Technology Used 🛠️

* **Language:** C (GNU C, no dependencies besides the C library, pthreads and SQLite)
* **Networking:** POSIX sockets
    * UDP for control messages: the IP table, join/leave notices, and the terminate signal
    * TCP for every file transfer and every request that needs an answer
* **Concurrency:** POSIX Threads (pthreads)
* **Database:** SQLite3 (on the Central Repository)
* **Build System:** Make
* **Platform:** Linux
* **Testing:** an end-to-end test script and GitHub Actions CI

---
## Features & Usage Guide ✨⌨️

### Key Features

* **Distinct user roles:** Super User (admin), Normal User (client), Central Repository (server). Each machine checks that commands come from, and go to, the right role.
* **Restricted to the network:** nodes only accept connections from addresses in the IP table, and only messages carrying the current session token.
* **Flexible file sharing:** SU -> NU, NU -> SU, NU -> NU, SU/NU -> CR, CR -> owner.
* **Verified transfers:** every file is checked for size and CRC-32 checksum. A file only appears under its real name once it has arrived complete, so you never see half-received files.
* **No silent overwrites:** a received file whose name is taken is saved as `name (1).ext`, `name (2).ext`, and so on.
* **Several transfers at once:** each node serves up to 16 transfers in parallel.
* **Flexible start order:** start the programs in any order. A node that starts late, or restarts, joins within a few seconds without restarting the others.
* **Large file support:** files are streamed over TCP in 64 KB chunks.

### Commands

#### On the Super User terminal (`./su`)

* `fnu <nu_ip> <filepath>`: Send a file to a Normal User.
* `fdel <cr_ip> <filepath>`: Deposit a file on the Central Repository. Once the CR confirms it has a verified copy, the local file is **removed**.
* `fsee <cr_ip>`: View all files currently stored on the Central Repository, with their size and owner.
* `fback <cr_ip> <filename>`: Retrieve one of your own stored files into `su_downloads/`. Once it has arrived intact, the CR **deletes its copy**.
* `cleardb <cr_ip>`: Delete every stored file and every record on the Central Repository.
* `kall`: Send a termination signal to all NUs and the CR, then exit.
* `help`: List the commands.

#### On the Normal User terminal (`./nu`)

* `fsu <su_ip> <filepath>`: Send a file to the Super User.
* `fnu <nu_ip> <filepath>`: Send a file to another Normal User.
* `fdel <cr_ip> <filepath>`: Deposit a file on the Central Repository (the local copy is removed once it is safely stored).
* `seemyfiles <cr_ip>`: View your own files stored on the Central Repository.
* `fback <cr_ip> <filename>`: Retrieve one of your own stored files into `nu_downloads/` (the CR then deletes its copy).
* `exit`: Leave the network and exit the Normal User program.
* `help`: List the commands.

*(Replace `<..._ip>` and `<filepath>`/`<filename>` with actual values. File names may contain spaces, e.g. `fsu 192.168.1.5 my report.pdf`.)*

#### Rules worth knowing

* A file you deposit with `fdel` is refused if a file with the same name is already stored for you; retrieve it with `fback` first. Your local copy is only removed after a successful deposit.
* File names must not start with `.` and must not contain `/` or control characters.
* The CR identifies the owner of a file by the address it came from. Retrieve your files from the same machine that stored them.
* If the Super User program is restarted, it starts a new session: restart the Normal Users and the Central Repository so they join it.

#### Where files go

| Program | Folder | Contents |
|---|---|---|
| Super User | `su_recv_from_nu/` | Files sent by Normal Users |
| Super User | `su_downloads/` | Files retrieved with `fback` |
| Normal User | `nu_recv_from_su/` | Files sent by the Super User |
| Normal User | `nu_recv_from_nu/` | Files sent by other Normal Users |
| Normal User | `nu_downloads/` | Files retrieved with `fback` |
| Central Repository | `cr_data_storage/<owner_ip>/` | Stored files, one folder per owner |
| Central Repository | `repository.db` | The SQLite list of stored files |

Folders are created in the directory you run the program from. When the CR starts, it checks that the database and `cr_data_storage/` agree. It adds records for stored files that have none, drops records whose file is gone, and moves files stored by older Dbin versions (`cr_data_storage/<ip>_<name>`) into the folder layout above.

---
## File Structure 📂

There are three directories: `Super_User`, `Normal_User` and `Central_Repository`. Each one contains:
* **.c file:** the complete program in a single file
* **Makefile:** builds the program
* **setup_firewall script:** opens the ports the program needs

Every directory is independent of the others. If you're running the Super User program on a machine, you don't need to download or build the other two programs there, and the same goes for Normal_User and Central_Repository.

Code that all three programs need sits in a block marked `===== BEGIN DBIN COMMON =====` / `===== END DBIN COMMON =====`, copied identically into each `.c` file so that each program stays self-contained. If you change it, change it in all three files; `tests/check_common.sh` reports any difference.

The `tests/` folder holds the end-to-end test and the check above. `.github/workflows/ci.yml` builds and tests every push.

---
## Ports 🔌

| Port | Protocol | Used by | Purpose |
|---|---|---|---|
| 8100 | UDP | Normal User | Receives the IP table and the terminate signal |
| 8101 | UDP | Central Repository | Receives the IP table and the terminate signal |
| 8102 | UDP | Super User | Receives join and leave notices |
| 9000 | TCP | all three | Files and requests |

Because every program listens on TCP port 9000, each machine runs one Dbin program, unless you use the single-machine setup described below.

---
## Dependencies 📦

* **GCC Compiler & Build Tools:** (`build-essential` on Debian/Ubuntu)
* **Make:** (included in `build-essential`)
* **SQLite3 Development Library:** (`libsqlite3-dev` on Debian/Ubuntu), required *only* for compiling the Central Repository.
* **python3:** only for running the end-to-end test.

---

## Installation and Building ⚙️

1.  **Clone the repository, or download the folder for your role.**

2.  **Install dependencies:** GCC, Make, and (for the CR machine) the SQLite3 development library, using your distribution's package manager.

3.  **Compile:** in the directory for the role, run `make`. Make rebuilds automatically when the `.c` file changes. `make clean` only removes the program; the CR's database and stored files are kept.

    For the Central Repository
    ```bash
    cd Central_Repository
    make
    ```
    For a Normal User
    ```bash
    cd Normal_User
    make
    ```
    For the Super User
    ```bash
    cd Super_User
    make
    ```
    This creates the executables `cr`, `nu` and `su` in their respective directories.

---

## Running the System ▶️

**Important:** all machines must be on the same Local Area Network (LAN), and every Dbin program must be the same version.

1.  **Configure firewalls:** before the first run on each machine, run the matching firewall script with `sudo`. You will be asked to confirm. The script enables `ufw`; if you reach the machine over SSH, run `sudo ufw allow ssh` first.
    * On the **Central Repository** machine: `sudo bash Central_Repository/setup_firewall_cr.sh`
    * On the **Normal User** machine(s): `sudo bash Normal_User/setup_firewall_nu.sh`
    * On the **Super User** machine: `sudo bash Super_User/setup_firewall_su.sh`

2.  **Start the programs, in any order:**
    * Central Repository: `./cr`
    * Normal User(s): `./nu`
    * Super User: `./su`

    The Super User asks for the number of Normal Users (0 to 50), then their **network IP addresses**, the Central Repository's address, and its own address. It repeats the question when an address is invalid or a duplicate, or when "its own address" doesn't belong to the machine. The SU then sends the IP table every few seconds and reports each node as it joins.

3.  **Use the system:** once the nodes have joined, use the commands listed in "Features & Usage Guide". `kall` on the Super User shuts every node down. `Ctrl+C` stops a single program cleanly.

### Trying it on one machine 🧪

Each program can use its own loopback address through the `DBIN_BIND_IP` environment variable. That way all the roles run on one Linux machine or VM, in separate terminals and separate folders:

```bash
# Terminal 1                           # Terminal 2
cd Central_Repository                  cd Normal_User
DBIN_BIND_IP=127.0.0.10 ./cr           DBIN_BIND_IP=127.0.0.11 ./nu

# Terminal 3: answer 1, 127.0.0.11, 127.0.0.10, 127.0.0.13
cd Super_User
DBIN_BIND_IP=127.0.0.13 ./su
```

To run a second Normal User, copy `nu` into another folder and start it with `DBIN_BIND_IP=127.0.0.12`. The firewall scripts are not needed for loopback addresses.

---

## Testing ✅

```bash
bash tests/check_common.sh   # the shared code block is identical in all three programs
bash tests/e2e.sh            # builds everything and runs a full session on one machine
```

The end-to-end test starts a CR, two NUs and an SU on loopback addresses and checks every command, including:
* transfers in every direction, names with spaces, a 5 MB file, simultaneous transfers and no-overwrite naming
* deposits, listings, retrieval and permissions on the CR
* refused connections from outside the network, wrong session tokens, spoofed terminate signals
* leaving and rejoining, `cleardb`, `kall`, and migrating files from the old storage layout

GitHub Actions runs both scripts, plus a build that treats compiler warnings as errors, on every push and pull request.

---

## License 📄

This project is licensed under the **MIT License**. See the `LICENSE` file for details.
