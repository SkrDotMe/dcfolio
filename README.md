# dctick

A lightweight live cryptocurrency tracker for the Linux terminal, written in
plain C. It shows live prices, line and candle charts,
trading volume, your holdings and price alerts, and works well over SSH.

```
 NIGHT/USDT  0.03207  ▼ -7.39% 24h                                       Binance 20:19:07
 High 0.03508  Low 0.03207  Vol 1.25M

 1h  24h  7d  30d  90d  1y  all   ▼ -24.36%  High 0.05862  Low 0.01511
                                                                          ⡰⢇
· ⣆ ·   ·   ·   ·   ·   ·   ·   ·   ·   ·   ·   ·   ·   ·   ·   ·   ·  ⣀⣀⡔⠁⠘⡄     0.05000
 ⡸⠘⡄ ⢠⢣                                                     ⡰⢱        ⢰⠁    ⢱
⢠⠃ ⢱⢀⠇ ⢇                                                   ⡰⠁ ⡇       ⡎     ⠈⡆
⠊   ⠋  ⠈⢆                                                  ⡇  ⠸⡀  ⢀⢄ ⢰⠁      ⠸⡀
·   ·   ⠈⢢  ·   ·   ·   ·   ·   ·   ·   ·   ·   ·   ·   · ⢰⠁·  ⢣·⢀⠎ ⠑⠎  ·   · ⢱   0.04000
          ⠑⠢⣀⣀         ⡠⡄                                 ⡸     ⠑⠎             ⡇
              ⢱  ⢀⡀  ⢀⡔⠁⢱        ⡠⡀                       ⡇                    ⢱
               ⢣⡠⠊⠈⠒⠎⠁   ⢣⣀⠔⠊⠉⠢⡀⡔⠁⠘⢄                     ⢠⠃                    ⠘  0.03207
·   ·   ·   ·   ⠁   ·   ·⠈⠁ ·  ⠈·   ⠣⡀  ·   ·   ·   ·   ·⢸  ·   ·   ·   ·   ·     0.03000
                                     ⠑⡄                 ⡰⠉
                                      ⢱           ⢀⠾⡀ ⢀⠞
·   ·   ·   ·   ·   ·   ·   ·   ·   ·  ⢇·   ·  ⡤⡀ ⡎ ⠘⣤⠃ ·   ·   ·   ·   ·   ·     0.02000
                                        ⠉⠉⠑⠤⢄⣠⠊ ⠈⠚
       14 Apr           14 Jun           14 Aug           14 Oct
 1-7 or ←/→ range  r refresh  q quit
```

## Build

You need a C compiler, make and the OpenSSL 3 development files
(`libssl-dev` on Debian and Ubuntu, `openssl-devel` on Fedora).

```sh
make
sudo make install          # optional, installs to /usr/local/bin
```

## Usage

```sh
dctick night                      # live chart of NIGHT
dctick btc eth night              # watchlist, Enter opens a chart
dctick night -r 7d                # start with the 7 day chart
dctick night -c eur               # prices in euros
dctick night --candles --volume   # candles with volume bars
dctick night:5000 btc:0.05        # include the value of your holdings
dctick night:5000@0.042           # and your profit, bought at 0.042 on average
dctick night -a 0.035 -b 0.030    # alert at 0.035 and above, 0.030 and below
dctick -1 btc                     # print once and exit, handy in scripts
dctick -l night btc               # NIGHT 0.03270 -5.4%  BTC 43339.61 -4.3%
dctick --json night btc           # the same values and more for scripts
```

| Option | Meaning |
|---|---|
| `-r`, `--range RANGE` | `1h`, `24h`, `7d`, `30d`, `90d`, `1y` or `all` (default `24h`) |
| `-c`, `--currency CODE` | quote currency (default `usd`) |
| `-i`, `--interval SEC` | refresh interval, 1-3600 seconds (default 5) |
| `-a`, `--above PRICE` | alert when the coin rises to this price |
| `-b`, `--below PRICE` | alert when the coin falls to this price |
| `--candles` | draw candles instead of a line |
| `--volume` | draw volume bars below the chart |
| `-1`, `--once` | print once and exit; automatic when not on a terminal |
| `-l`, `--line` | print all coins on one short line and exit |
| `-j`, `--json` | print the values as JSON and exit |
| `--ascii`, `--unicode` | force plain ASCII or Braille drawing |
| `--no-color` | disable colors; the `NO_COLOR` variable works too |

| Key | Action |
|---|---|
| `↑` `↓`, `Tab` | change the coin |
| `Enter`, `Esc` | open the chart, return to the watchlist |
| `1`-`7`, `←` `→` | change the chart range |
| `c` | switch between line and candles |
| `v` | show or hide volume |
| `r` | refresh now |
| `q`, `Ctrl-C` | quit |

### Candles and volume

```
╷┃┃ ┃┃  · ╽╽·   ·   ·   ·   ·   ·   ·   ·   ·   ·   ·   ·   ·   ·   ·   0.04500
┃┃╵  ╹┃┃ ╿╿╿┃ ╷┃┃╻
 ╵    ╵╵    ╿ ╿╿ ╿ ┃╽╷
                    ╿┃╻
                      ┃ ╻╻ ┃┃ ╽  ╻ ╽╻
                        │╹╿╹  ╹╿┃╿ ╵┃│╻ ╻╷╷       ╷
·   ·   ·   ·   ·   ·   ·   ·   ·   ╹╹╿ ╹╹╿┃·╽╻ ┃ ┃╻╻╻ ╷·│  ·   ·   ·   0.04000
            ██                                                          316.02K
            ██▂▁                          ▁     ▁▁
      ▁   ▇ ████▂     ▃▃ ▁▃   ▂    ▁ █    █     ██  ▂      ▅▅  ▂
▆▇▅▅▂▂█▅▅▂█▅█████▆▆▄█▅██▆██▇▅▅█▆▄▅▅█████▃▄█▃▃█▆▃██▇▃█▅▅▆▄▇▃██▂▃█▃▃▃
```

When a range has more candles than the terminal has columns, neighbouring
candles are merged. The number beside the volume bars is the largest bar, in the
quote currency. CoinGecko offers no volume per candle, so coins from there have
no volume bars, and their candles are built from price samples.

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

### Alerts

`--above` and `--below` apply to the coin before them, so each coin can have its
own limits: `dctick btc -b 40000 night -a 0.035`. When a limit is reached, the
terminal bell rings once, the price is highlighted, and a message stays at the
bottom until you press a key. The alert is armed again once the price has moved
0.5 % back. Only the price at each refresh is checked, so a spike between two
refreshes can go unnoticed. Alerts work only while dctick is running.

The limits are shown above the chart and in the watchlist. Those that also run a
command of yours (see below) are marked `(custom)`, or `*` in the watchlist.

#### Running your own command

The configuration file can name a command to run when an alert fires, for
example to send a push message with [ntfy](https://ntfy.sh):

```
on_above = ntfy publish mytopic "%coin% rose above %limit% and is now %price%"
on_below = ntfy publish mytopic "%coin% fell below %limit% and is now %price%"
```

| Placeholder | Example |
|---|---|
| `%coin%` | `NIGHT` |
| `%price%` | `0.03512` |
| `%limit%` | `0.035` |
| `%currency%` | `USDT` |
| `%change%` | `+4.2%`, the change in 24 hours |
| `%time%` | `20:19:07` |

Quotes group words as in a shell, but no shell is involved, so aliases, `~`,
pipes and variables do not work; put those in a script and run that. The command
runs in the background and its output is discarded. If it cannot be started or
fails, dctick says so at the bottom of the screen. To test it, set a limit that
is already passed: `dctick btc --above 1`.

Commands run only in the live view, not with `--once`, `--line` or `--json`.

### Status bars

`--line` prints plain text, for example for tmux:

```
set -g status-interval 60
set -g status-right "#(dctick --line night btc)"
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
- If a coin fails, its `error` tells why, and the exit status is 1.

For example, with [jq](https://jqlang.org):

```sh
dctick --json night | jq '.[0].price'
dctick --json btc eth | jq -r '.[] | "\(.symbol) \(.price)"'
```

## Configuration

dctick reads `~/.config/dctick/config` (or `$XDG_CONFIG_HOME/dctick/config`) if
it exists. With coins listed there, plain `dctick` is enough.

[config.example](config.example) lists every setting and is a good start:

```sh
mkdir -p ~/.config/dctick
cp config.example ~/.config/dctick/config
```

A configuration in use might look like this:

```
# one line per coin, with optional holdings, average price and alert limits
coin = night hold=5000 avg=0.042 above=0.035 below=0.030
coin = btc hold=0.05 avg=39500
coin = eth

currency = eur
range = 7d
interval = 10
candles = yes
volume = yes
```

Command line options override the file. Coins on the command line replace the
listed ones, but keep the settings given for them in the file. Average prices and
alert limits are in the currency of the file, so they are ignored if you choose
another one with `--currency`.

## Data sources

No account or API key is needed.

1. **Binance** public market data is used when the pair exists. With the default
   currency this is the USDT pair, which tracks the US dollar closely but not
   exactly.
2. **Kraken** is tried next. It covers many euro pairs, such as NIGHT/EUR. Prices
   are refreshed at most every 2 seconds.
3. **CoinGecko** is the fallback for everything else. Its free data updates about
   once a minute, so dctick does not poll it more often. Its history is limited
   to one year (also for `all`), and it allows only a few requests per minute.
   If you hit the limit, dctick waits and retries.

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

How it gets there:

- One thread sleeps in `ppoll()` until a key is pressed or a refresh is due.
- One TLS connection per source is kept open, and resumed cheaply if it drops.
- All coins of a source are updated with a single request.
- Chart history is cached, and only new candles are downloaded.
- Only the screen rows that changed are sent, in a single write.

## Terminal notes

Colors are the standard 16 ANSI colors, so they follow your terminal theme.
Braille characters are used when the locale is UTF-8, and plain ASCII otherwise.
If your SSH session has no UTF-8 locale but your terminal supports it, use
`--unicode`.

## Disclaimer

Prices come from third parties and may be delayed or wrong. This is not
financial advice. The project is not affiliated with Binance, Kraken or CoinGecko.

## License

[MIT](LICENSE)
