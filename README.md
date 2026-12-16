# dctick

A lightweight live cryptocurrency tracker for the Linux terminal, written in
plain C. It shows the current price and a chart, and works well over SSH.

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
dctick night             # live view of NIGHT
dctick btc eth night     # several coins, switch with Tab
dctick night -r 7d       # start with the 7 day chart
dctick night -c eur      # prices in euros
dctick -1 btc            # print once and exit, handy in scripts
```

| Option | Meaning |
|---|---|
| `-r`, `--range RANGE` | `1h`, `24h`, `7d`, `30d`, `90d`, `1y` or `all` (default `24h`) |
| `-c`, `--currency CODE` | quote currency (default `usd`) |
| `-i`, `--interval SEC` | refresh interval, 1-3600 seconds (default 5) |
| `-1`, `--once` | print once and exit; automatic when not on a terminal |
| `--ascii`, `--unicode` | force plain ASCII or Braille drawing |
| `--no-color` | disable colors; the `NO_COLOR` variable works too |

| Key | Action |
|---|---|
| `1`-`7`, `←` `→` | change the chart range |
| `Tab`, `↑` `↓` | change the coin |
| `r` | refresh now |
| `q`, `Ctrl-C` | quit |

## Data sources

No account or API key is needed.

1. **Binance** public market data is used when the pair exists. With the default
   currency this is the USDT pair, which tracks the US dollar closely but not
   exactly.
2. **CoinGecko** is the fallback for other coins and currencies. Its free data
   updates about once a minute, so dctick does not poll it more often. Its
   history is limited to one year (also for `all`), and it allows only a few
   requests per minute. If you hit the limit, dctick waits and retries.

If several coins share a ticker, CoinGecko's largest one by market cap is used.
To pick another, pass its CoinGecko id if the id contains a dash, for example
`midnight-3`.

## Resource usage

Measured on x86-64 Ubuntu (WSL 2) with a 100x30 terminal and the default 5
second interval:

| | |
|---|---|
| CPU | about 4-6 ms per minute (under 0.01 % of one core) |
| Wakeups | about 22 per minute |
| Memory | 10 MB resident, of which 2.2 MB is private |
| Terminal output | about 4.5 KB per minute |
| Binary | 55 KB |

How it gets there:

- One thread sleeps in `ppoll()` until a key is pressed or a refresh is due.
- A single TLS connection is kept open, and resumed cheaply if it drops.
- Chart history is cached, and only new candles are downloaded.
- Only the screen rows that changed are sent, in a single write.

## Terminal notes

Colors are the standard 16 ANSI colors, so they follow your terminal theme.
Braille characters are used when the locale is UTF-8, and plain ASCII otherwise.
If your SSH session has no UTF-8 locale but your terminal supports it, use
`--unicode`.

## Disclaimer

Prices come from third parties and may be delayed or wrong. This is not
financial advice. The project is not affiliated with Binance or CoinGecko.

## License

[MIT](LICENSE)
