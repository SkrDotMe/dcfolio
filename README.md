# dcfolio

A lightweight live cryptocurrency tracker for the Linux terminal, written in
plain C. It shows live prices, line and candle charts,
trading volume, your holdings and price alerts, and works well over SSH.

![Seven day line chart of NIGHT with a holding, its profit or loss and alert limits](screenshots/chart.png)

![Watchlist of five coins with holdings, alert limits and 24 hour charts](screenshots/watchlist.png)

The holdings and limits in the screenshots are made up.

## Build

You need a C compiler, make and the OpenSSL 3 development files
(`libssl-dev` on Debian and Ubuntu, `openssl-devel` on Fedora).

```sh
make
sudo make install          # optional, installs to /usr/local
```

This also installs the manual pages: `man dcfolio` for the program and
`man 5 dcfolio` for the configuration file. Without installing, read them with
`man ./dcfolio.1`. `sudo make uninstall` removes everything again.

### Optional: libraries for the debug build

**You can skip this.** Building with `make`, installing and using dcfolio do not need it.
Only `make debug`, a build for developers, uses AddressSanitizer and
UndefinedBehaviorSanitizer, which look for memory errors. If the linker then says
`cannot find libasan.so`, install them:

| System | Command |
|---|---|
| Fedora, RHEL, Rocky, Alma | `sudo dnf install libasan libubsan` |
| Debian, Ubuntu | `sudo apt install build-essential`, which has them |

### Coming from dctick

Up to version 1.13 this program was called dctick. Quit it, and remove the old one:

```sh
systemctl --user disable --now dctick    # only if you use the service
rm -f ~/.config/systemd/user/dctick.service
sudo rm -f /usr/local/bin/dctick /usr/local/share/man/man[15]/dctick.[15]
```

At its first start dcfolio moves `~/.config/dctick` and `~/.local/state/dctick` to the
new name, so your settings, alerts and coins stay as they are. If you use the service,
install [dcfolio.service](dcfolio.service) as told [below](#alerts-in-the-background).

## Usage

```sh
dcfolio night                      # live chart of NIGHT
dcfolio btc eth night              # watchlist, Enter opens a chart
dcfolio night -r 7d                # start with the 7 day chart
dcfolio night -c eur               # prices in euros
dcfolio night --candles --volume   # candles with volume bars
dcfolio night:5000 btc:0.05        # include the value of your holdings
dcfolio night:5000@0.042           # and your profit, bought at 0.042 on average
dcfolio night -a 0.035 -b 0.030    # alert at 0.035 and above, 0.030 and below
dcfolio night -m 5%                # alert at each 5 % move up or down
dcfolio --watch                    # only watch the alerts, no display
dcfolio -1 btc                     # print once and exit, handy in scripts
dcfolio -l night btc               # NIGHT 0.03270 -5.4%  BTC 43339.61 -4.3%
dcfolio --json night btc           # the same values and more for scripts
```

| Option | Meaning |
|---|---|
| `-r`, `--range RANGE` | `1h`, `24h`, `7d`, `30d`, `90d`, `1y` or `all` (default `24h`) |
| `-c`, `--currency CODE` | quote currency (default `usd`) |
| `-i`, `--interval SEC` | refresh interval, 1-3600 seconds (default 5) |
| `-a`, `--above PRICE` | alert when the coin rises to this price |
| `-b`, `--below PRICE` | alert when the coin falls to this price |
| `-m`, `--move PERCENT` | alert each time the coin has moved this much, see [Move alerts](#move-alerts) |
| `-t`, `--theme NAME` | color theme, see [Themes](#themes) |
| `--candles` | draw candles instead of a line |
| `--volume` | draw volume bars below the chart |
| `-w`, `--watch` | only watch the alerts, for running in the background |
| `-1`, `--once` | print once and exit; automatic when not on a terminal |
| `-l`, `--line` | print all coins on one short line and exit |
| `-j`, `--json` | print the values as JSON and exit |
| `-p`, `--private` | [do not show what you own](#privacy-mode) |
| `--ascii`, `--unicode` | force plain ASCII or Braille drawing |
| `--no-color` | disable colors; the `NO_COLOR` variable works too |

| Key | Action |
|---|---|
| `↑` `↓`, `j` `k`, `Tab` | change the coin |
| `Enter`, `Esc` | open the chart, return to the watchlist |
| `1`-`7`, `←` `→` | change the chart range |
| `c` | switch between line and candles |
| `v` | show or hide volume |
| `h` | [past alerts](#past-alerts) |
| `p` | [value of all holdings](#portfolio) over time |
| `d` | [report](#report) of how the coins did |
| `s` | sort by change, value or name |
| `+`, `-` | [add a coin](#adding-coins), remove the selected one |
| `x` | [privacy mode](#privacy-mode) on or off |
| `t` | choose a color theme |
| `u`, `l` | set or remove the upper and lower [limit](#alerts) of the coin |
| `m` | set or remove the [move alert](#move-alerts) of the coin |
| `b` | count its move alert from the current price |
| `r` | refresh now |
| `?`, `F1` | show the keys |
| `q`, `Ctrl-C` | quit |

### Candles and volume

![Thirty day candle chart of BTC with volume bars](screenshots/candles.png)

When a range has more candles than the terminal has columns, neighbouring
candles are merged. The number beside the volume bars is the largest bar, in the
quote currency. CoinGecko offers no volume per candle, so coins from there have
no volume bars, and their candles are built from price samples.

### Themes

![The same chart in different themes](screenshots/themes.png)

| Theme | |
|---|---|
| `default` | the 16 standard colors, so it follows the colors of your terminal |
| `midnight` | dark blue with clear colors |
| `nord`, `gruvbox`, `dracula`, `solarized`, `tokyo-night`, `catppuccin`, `rose-pine` | the well-known palettes |
| `ember` | glowing reds and yellows |
| `paper`, `snow` | light: warm and cool |
| `green`, `amber` | old monitors |
| `contrast` | strong colors on black, the easiest to read |
| `colorblind` | nothing depends on telling red from green |
| `mono` | grays only |
| `terminal` | the 16 colors and the background of your terminal |
| `aurora`, `forest`, `candy`, `lagoon`, `neon`, `fjord`, `harvest` | more colorful ones |
| `slate`, `teletext` | calm grays; bright colors on black, like on an old TV |

Press `t` and go through them with the arrow keys. `Enter` keeps the one on the
screen, `Esc` brings the old one back. It is saved as
`theme = nord` in the configuration file; `--theme nord` chooses one for one time.
All but `default`, `mono` and `terminal` need a terminal with 256 colors.

### Settings shared by the dc programs

This is optional. If you make the file `~/.config/dc/config`, all dc programs that
know it take their theme from there, and `t` in one of them changes it for all:

```ini
theme = nord
background = theme   # or terminal: leave the background alone
color = auto         # or none, 16, 256, true
ascii = no
```

A theme on the command line or in the configuration file of dcfolio goes before
it. Your own themes can be in `~/.config/dc/themes/NAME.theme`, with lines such as
`background = #101418`; the names of the colors are in `dckit.h`.

### Holdings

Write the amount after the coin, as in `night:5000`, to see its value and how
much that value changed in 24 hours. The watchlist also shows the total. If some
price is missing, the total is marked `partial`.

Add the average price you paid for one coin, as in `night:5000@0.042`, to see
your profit or loss (P/L) as an amount and as a percentage of the cost:

```
 Holding 5000 = 152.10 EUR  -8.80 24h  Avg 0.042  P/L -57.90 -27.6%
```

Include trading fees in the average if you want them counted. The total P/L
covers only the coins that have an average price.

With the default currency, USDT
and USD prices are added together as if they were equal. Amounts given on the
command line are visible to other users of the machine and stay in your shell
history; the configuration file avoids both.

### Other assets

Money and things that no exchange lists count too. Give them in the configuration
file:

```
asset = usd hold=1500
asset = eur hold=800 avg=1.05
asset = u-coin hold=120 price=2.5usd avg=1.8usd
```

An asset without a price is a currency, and its exchange rate comes from CoinGecko
once an hour. USDT and USDC count as US dollars. For anything else, write what one is
worth as `price`; it stays the same until you change it. `price` and `avg` can end with
a currency, and are otherwise in the currency of the file. The name can have up to 15
letters, digits and the characters `-/._+`, such as `u-coin/a`.

Assets are listed below the coins and count in the total, the portfolio and `--json`.
The amount is shown after them, millions in a short form such as `~5.9M owned`.
Their values have no history, so they never add to the change in 24 hours. They are
left out when you name coins on the command line.

### Portfolio

![Thirty day chart of the value of three holdings](screenshots/portfolio.png)

Press `p` to see the value of all your holdings as one chart, with the share of each
coin. The chart shows what the amounts you own **now** were worth at past prices;
dcfolio does not know when you bought them. It starts where every coin has a price,
so one young coin makes it shorter. If all coins have an average price, the total
paid is drawn as a line. [Other assets](#other-assets) count at their present value all
the time.

### Report

Press `d` for a report of the range chosen with `1`-`7`: how much each coin and your
holdings rose or fell, the high and the low, the volume traded, and the alerts that
fired. The coins are listed from the best to the worst. Nothing is sent anywhere.

### Privacy mode

Press `x` to hide what you own, for example before you share your screen, and again to
show it. `dcfolio --private` starts with it on. Amounts, values, average prices and
profits are left out of every view, as well as of `--once` and `--json`; the portfolio
does not open, and the list is not sorted by value. The mode is not remembered: without
the option everything is shown at the next start.

### Adding coins

Press `+` and type a ticker to add a coin, or `sol:5@150` if you own 5 bought at 150
on average. `-` removes the selected coin. The configuration file is not changed: what
you add or remove is kept in `~/.local/state/dcfolio/coins`. Coins that were given on
the command line change only until you quit.

### Alerts

`--above` and `--below` apply to the coin before them, so each coin can have its
own limits: `dcfolio btc -b 40000 night -a 0.035`. In dcfolio, set them with `u` and
`l`; `0` turns one off.

When a limit is reached, the terminal bell rings once, the price is highlighted, and
a message stays at the bottom for 30 seconds or until you press a key. If your command
failed, that is shown until you press a key. The alert is armed again once the price
has moved 0.5 % back. Only the price at each refresh is checked, so a spike between
two refreshes can go unnoticed. Alerts work only while dcfolio is running; see
[Alerts in the background](#alerts-in-the-background) for a way to keep it so.

The limits are shown above the chart and in the watchlist. The chart also has a
line at each limit, at your average price and at the base price of a move alert,
unless it is far from the prices shown: `≥` marks an upper limit, `≤` a lower one,
`@` the average and `=` the base price.

Limits that also run a command of yours (see below) are marked `(custom)`, or `*`
in the watchlist.

#### Move alerts

A move alert fires when the price has moved a given percentage up or down from a
base price, however long that takes. Press `m` to set one for the selected coin:
type the percentage and press `Enter`, or `0` to turn it off. It can also be set in
the configuration file:

```
coin = night move=5%
coin = eth move=10% base=1500
```

The base price is the price when the alert is set, or the one given with `base`.
Press `b` to make the current price of the selected coin the new base. When an alert
fires, its price becomes the base, so the next alert takes a further move in either
direction:

| Price | Alert | Next alerts at |
|---|---|---|
| 0.0340 | base price | 0.0323 and 0.0357 |
| 0.0357 | +5 % | 0.0339 and 0.0375 |
| 0.0375 | +5 % | 0.0356 and 0.0394 |

Move alerts are kept in `~/.local/state/dcfolio` (or `$XDG_STATE_HOME/dcfolio`), so a
move that happens while dcfolio is not running is noticed at the next start. The
configuration file is never changed. What you set with `m`, `b`, `u` and `l` stays in
force until you change the same setting of that coin in the file.

With `--move 5%` on the command line the base is the price at the start, and
nothing is saved.

#### Past alerts

Press `h` to see past alerts, the newest first. `←` `→` or `Tab` shows only those of
one coin: the coins that have any are in the top row. About a thousand are kept in
`~/.local/state/dcfolio/alerts`, also those that fired while only `dcfolio --watch` was
running.

#### Quiet hours

With this in the configuration file no command is run between 23 and 7, and the
terminal does not beep:

```
quiet = 23-07
on_summary = ntfy publish mytopic "%count% alerts: %summary%"
```

The alerts are still shown and kept. When the quiet hours end, `on_summary` is run once
if there were any, with a summary such as `NIGHT 3 alerts, 0.04020 to 0.04190 USDT
(+4.2%); BTC below 45000 at 44980.00 USDT`. Minutes work too: `22:30-7:15`. The times
are in the time zone of the machine.

#### Running your own command

The configuration file can name a command to run when an alert fires, for
example to send a push message with [ntfy](https://ntfy.sh):

```
on_above = ntfy publish mytopic "%coin% rose above %limit% and is now %price%"
on_below = ntfy publish mytopic "%coin% fell below %limit% and is now %price%"
on_move = ntfy publish mytopic "%coin% moved %move% from %base% to %price%"
```

| Placeholder | Example |
|---|---|
| `%coin%` | `NIGHT` |
| `%price%` | `0.03512` |
| `%limit%` | `0.035`, or `5%` in `on_move` |
| `%currency%` | `USDT` |
| `%change%` | `+4.2%`, the change in 24 hours |
| `%time%` | `20:19:07` |
| `%move%` | `+5.31%`, only in `on_move` |
| `%base%` | `0.03400`, the price it moved from, only in `on_move` |

Quotes group words as in a shell, but no shell is involved, so aliases, `~`,
pipes and variables do not work; put those in a script and run that. The command
runs in the background and its output is discarded. If it cannot be started or
fails, dcfolio says so at the bottom of the screen. To test it, set a limit that
is already passed: `dcfolio btc --above 1`.

Commands run in the live view and with `--watch`, not with `--once`, `--line` or
`--json`.

#### Alerts in the background

`dcfolio --watch` shows nothing but watches the coins that have an alert, writes a
line to its output when one fires, and runs your command. It needs no terminal and
keeps trying when the network is down. [dcfolio.service](dcfolio.service) runs it
as a systemd user service:

```sh
mkdir -p ~/.config/systemd/user
cp dcfolio.service ~/.config/systemd/user/
systemctl --user enable --now dcfolio
loginctl enable-linger            # keep it running while you are logged out
journalctl --user -u dcfolio      # what has happened
```

The service reads the configuration file when it starts, so restart it after a
change: `systemctl --user restart dcfolio`. Alerts and coins that you change in dcfolio
itself need no restart. The service may not have the same `PATH` as your shell; if
your command is not found, give its full path.

If you open dcfolio while the service runs, alerts from the configuration file
still show on the screen, but only the service runs the command, so you get one
message and not two. A move alert is the exception: whichever notices the move
first runs the command. Alerts given on the command line run it as usual.

### Status bars

`--line` prints plain text, for example for tmux:

```
set -g status-interval 60
set -g status-right "#(dcfolio --line night btc)"
```

### JSON

`--json` prints an array with one object per coin:

```
[
  {"symbol":"NIGHT","currency":"USDT","source":"Binance","price":0.03238,
   "change_24h_percent":-6.74,"high_24h":0.03508,"low_24h":0.03187,
   "volume_24h":1353552.502,"market_cap":null,"updated":1797453542,
   "amount":5000,"value":161.9,"value_change_24h":-11.7,"average_price":0.042,
   "profit":-48.1,"profit_percent":-22.9,"error":null}
]
```

- Unknown values are `null`. `market_cap` is known only for coins from CoinGecko.
- `updated` is a Unix timestamp, and `volume_24h` is in the quote currency.
- The fields from `amount` to `profit_percent` exist only for coins with a holding.
  Those from the configuration file count too, so check before sharing the output.
- [Other assets](#other-assets) follow the coins with the same fields. Those that they
  do not have, such as `source` and `change_24h_percent`, are `null`.
- If a coin fails, its `error` tells why, and the exit status is 1.

For example, with [jq](https://jqlang.org):

```sh
dcfolio --json night | jq '.[0].price'
dcfolio --json btc eth | jq -r '.[] | "\(.symbol) \(.price)"'
```

## Configuration

dcfolio reads `~/.config/dcfolio/config` (or `$XDG_CONFIG_HOME/dcfolio/config`) if
it exists. With coins listed there, plain `dcfolio` is enough.

[config.example](config.example) lists every setting and is a good start:

```sh
mkdir -p ~/.config/dcfolio
cp config.example ~/.config/dcfolio/config
```

A configuration in use might look like this:

```
# one line per coin, with optional holdings, average price and alert limits
coin = night hold=5000 avg=0.042 above=0.035 below=0.030
coin = btc hold=0.05 avg=39500
coin = eth move=5%

# other things you own
asset = eur hold=800
asset = u-coin hold=120 price=2.5usd

currency = eur
range = 7d
interval = 10
theme = nord
sort = value
quiet = 23-07
candles = yes
volume = yes
```

Command line options override the file. Coins on the command line replace the
listed ones, but keep the settings given for them in the file. Average and
base prices and alert limits are in the currency of the file, so they are ignored
if you choose another one with `--currency`.

## Data sources

No account or API key is needed.

1. **Binance** public market data is used when the pair exists. With the default
   currency this is the USDT pair, which tracks the US dollar closely but not
   exactly.
2. **Kraken** is tried next. It covers many euro pairs, such as NIGHT/EUR. Prices
   are refreshed at most every 2 seconds.
3. **CoinGecko** is the fallback for everything else. Its free data updates about
   once a minute, so dcfolio does not poll it more often. Its history is limited
   to one year (also for `all`), and it allows only a few requests per minute.
   If you hit the limit, dcfolio waits and retries. The exchange rates for
   [other assets](#other-assets) also come from here, if any are needed.

If several coins share a ticker, CoinGecko's largest one by market cap is used.
To pick another, pass its CoinGecko id if the id contains a dash, for example
`midnight-3`.

## Resource usage

Measured on x86-64 Ubuntu (WSL 2) with a 100x30 terminal and the default 5
second interval:

| | one coin | list of four, two sources |
|---|---|---|
| CPU per minute | about 4 ms (6 ms with candles and volume) | about 7 ms |
| Wakeups per minute | about 22 | about 35 |
| Terminal output per minute | 3-8 KB | about 9 KB |
| Memory (private) | 10 MB (2.2 MB) | 10 MB (2.4 MB) |

With `--watch` and two coins it takes about 3 ms of CPU and 24 wakeups per minute.

How it gets there:

- One thread sleeps in `ppoll()` until a key is pressed or a refresh is due.
- One TLS connection per source is kept open, and resumed cheaply if it drops.
- All coins of a source are updated with a single request.
- Chart history is cached, and only new candles are downloaded.
- Only the screen rows that changed are sent, in a single write.

## Terminal notes

By default the colors are the standard 16 ANSI colors, so they follow the colors of
your terminal.
Braille characters are used when the locale is UTF-8, and plain ASCII otherwise.
If your SSH session has no UTF-8 locale but your terminal supports it, use
`--unicode`.

## Disclaimer

Prices come from third parties and may be delayed or wrong. This is not
financial advice. The project is not affiliated with Binance, Kraken or CoinGecko.

## License

[MIT](LICENSE)
