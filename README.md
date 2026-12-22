# dctop

A colorful process viewer for the Linux terminal that remembers. Every program
has a color of its own, and you can rewind to see what was busy a moment ago.
Written in plain C with nothing but libc.

![Processor use by program over time, the process list and the map](screenshots/main.png)

`top` shows what is happening now. When the fan has just stopped, that is too
late. dctop keeps the whole process table of the last minutes in memory:

* **The river** on top shows which programs used the machine over time, stacked
  in their own colors.
* **Rewind** with `←` and `→`, or click the river. The list, the map and all
  numbers show that moment, including processes that have exited since. `x`
  goes to the busiest moment.
* **The map** shows how programs share the processor or the memory. All
  processes of a program are one tile.
* **Each row has its history**, so a short spike looks different from steady
  load.
* **Select a process** and its program lights up in the river and on the map.
* Processes that just exited stay in the list for a few samples, marked with
  `†`. New ones have a green `+`.

![Rewound to an earlier moment, with the details of one process](screenshots/rewind.png)

![Memory by program](screenshots/memory.png)

The programs in the screenshots are test scripts with made-up names.

## Build

You need Linux, a C compiler (GCC or Clang) and make. There are no other
dependencies, not even ncurses.

```sh
make
sudo make install     # optional, installs to /usr/local
```

Without make: `cc -O2 -o dctop dctop.c`. `make static` builds one file that
runs on any distribution with the same processor architecture, if the static
libc is installed.

## Usage

```sh
dctop                  # live view
dctop -m               # begin with memory
dctop -g               # one row per program
dctop -T               # process tree
dctop -f postgres      # only matching processes
dctop -d 0.5           # two samples a second
dctop -1 -n 10         # print the ten busiest and exit
```

| Option | Meaning |
|---|---|
| `-d`, `--delay SEC` | seconds between samples, 0.1-60 (default 1) |
| `-s`, `--sort KEY` | `cpu`, `mem`, `pid`, `time`, `user` or `name` |
| `-f`, `--filter TEXT` | show only matching processes |
| `-u`, `--user NAME` | show only processes of this user |
| `-m`, `--memory` | begin with memory instead of the processor |
| `-g`, `--group` | one row per program |
| `-T`, `--tree` | process tree |
| `-w`, `--whole` | 100 % is the whole machine, not one core |
| `-t`, `--theme NAME` | `aurora`, `ember`, `lagoon` or `paper` (light) |
| `-1`, `--once` | print a table and exit; default without a terminal |
| `-n`, `--lines N` | rows in that table (default 20) |
| `--colors N` | `0`, `16`, `256` or `24bit`; normally detected |
| `--ascii`, `--unicode` | force plain ASCII or Unicode drawing |
| `--no-mouse` | leave the mouse to the terminal |

| Key | Action |
|---|---|
| `↑` `↓` `PgUp` `PgDn` | select a process |
| `←` `→`, `[` `]` | rewind or go forward one sample, ten samples |
| `x` | go to the busiest moment |
| `Space` | freeze the view, or return to live |
| `Enter` | details of the process; with `g`, the processes of the program |
| `Esc` | step back, in the end to live |
| `v` | processor or memory |
| `g`, `t` | one row per program, process tree |
| `Tab` | change the layout |
| `/` | filter by name, command, user or pid |
| `P` `M` `T` `N` `U` `I` | sort by CPU, memory, time, pid, user, name |
| `R` | reverse the order |
| `k` | send a signal |
| `n` | change the nice value |
| `w` | 100 % is one core, or the whole machine |
| `K` | show or hide kernel threads |
| `+` `-` | sample more or less often |
| `c` | next color theme |
| `?`, `q` | help, quit |

The mouse works too: click the river, a tile, a row or a column heading. Hold
`Shift` to select text in most terminals.

## Good to know

* The gray part of the river is use that belongs to no visible process:
  processes that lived shorter than one sample, the kernel, and processes
  outside your container.
* The scale of the river is a share of the whole machine and adapts to the
  load. In the list, 100 % is one core, as in `top`.
* The map is calm on purpose. It shows at most seven programs and an average
  of the last ten samples. The numbers are always up to date, but the tiles
  move only when the shares have changed clearly, at most every five seconds.
  Select a program to see its share and its number of processes.
* Memory is the resident size, as in `top`. Memory that processes share is
  counted for each of them, so the river is scaled to the real total.
* dctop remembers 900 samples, 15 minutes at the default rate. With very many
  processes it remembers less, as the history is limited to 24 MiB.
* A signal goes only to the process you chose, even if its pid was reused
  while the menu was open.
* If your terminal supports 24-bit color but dctop does not notice it, set
  `COLORTERM=truecolor` or use `--colors 24bit`.

## License

MIT, see [LICENSE](LICENSE).
