# httpdate

[![main](https://github.com/twekkel/httpdate/actions/workflows/main.yml/badge.svg)](https://github.com/twekkel/httpdate/actions/workflows/main.yml)


### Time synchronization... quick and dirty

```
date -s "`curl --head -s https://example.com | grep -i "Date: " | cut -d' ' -f2-`"
```

### Better solution... httpdate

`httpdate` is the modern successor to [`htpdate`](https://github.com/twekkel/htpdate). Like its predecessor, it synchronizes time using HTTP date headers, making it useful on networks where NTP is blocked but web access through HTTP or HTTPS proxies is permitted. Built with `libcurl`, it supports HTTP, HTTPS, HTTP/2, and proxy servers (including authentication). It refines time estimation by trusting the most reliable server (lowest jitter, bisected finest) while the coarser-polled peers only reject false tickers, smoothing the estimate over recent rounds, and includes optional clock-frequency drift compensation for continuous daemon operation.

## Requirements

- A C compiler and development tools
- libcurl development headers and library
- Network access to the configured HTTP/HTTPS servers

Accuracy depends on server quality, network latency, and the precision setting. If you need a more established time-synchronization solution, consider `chrony` or `ntpd`.

## Build and install

The exact package names for the compiler and libcurl development files depend on your operating system.

### Dependencies

On Debian/Ubuntu systems, install the required build tools and libcurl development package:

```sh
sudo apt update
sudo apt install build-essential libcurl4-openssl-dev
```

### Compile, test, and install `httpdate`

```sh
make
make test
sudo make install
```

Check the installed version and command-line options:

```sh
/usr/local/sbin/httpdate -v
/usr/local/sbin/httpdate -h
```

## Systemd integration

### Create a dedicated user and group

Run the following on a system that uses `useradd` and `groupadd`:

```sh
sudo groupadd --system httpdate
sudo useradd --system \
  --gid httpdate \
  --no-create-home \
  --home-dir /nonexistent \
  --shell /usr/sbin/nologin \
  httpdate
```

If the `httpdate` group or user already exists, do not create it again. Check the existing account and adapt the commands to your distribution's account-management tools if necessary.

### Configure systemd

Create `/etc/systemd/system/httpdate.service`:

```ini
[Unit]
Description=HTTP Date Time Synchronization Daemon
After=network-online.target
Wants=network-online.target

[Service]
Type=simple
ExecStart=/usr/local/sbin/httpdate -F example.com https://example.com example.net
User=httpdate
Group=httpdate
CapabilityBoundingSet=CAP_SYS_TIME
AmbientCapabilities=CAP_SYS_TIME
Restart=on-failure
RestartSec=30

[Install]
WantedBy=multi-user.target
```

This configuration runs `httpdate` under the dedicated `httpdate` account. The configured hosts and URLs are queried as supplied; if a server does not return a usable HTTP `Date` header, that sample is ignored.

`CAP_SYS_TIME` allows the service to adjust the system clock without running as root. Keep this capability limited to the service, as changing system time is a privileged operation.

`CAP_NET_BIND_SERVICE` allows the service to bind privileged ports below 1024. It is required when the NTP server is enabled with `-S`, which listens on UDP port 123.

Load the unit, enable it at boot, and start it:

```sh
sudo systemctl daemon-reload
sudo systemctl enable --now httpdate.service
```

## Check service status and logs

```sh
systemctl status httpdate.service
journalctl -u httpdate.service
journalctl -u httpdate.service -f
```

To restart or stop the service:

```sh
sudo systemctl restart httpdate.service
sudo systemctl stop httpdate.service
```

## Running from cron

If you prefer cron over a systemd service, you can run httpdate periodically. Setting or adjusting the clock requires root, so use root's crontab.

For example, a daily time synchronization,
```
7 3 * * * /usr/local/sbin/httpdate -a www.example.com >/dev/null
```

## Command-line options

| Option | Description |
| --- | --- |
| `-4` | Force IPv4 resolution. |
| `-6` | Force IPv6 resolution. |
| `-a` | Adjust time gradually using the system clock adjustment interface; offsets larger than 1 s step the clock. |
| `-c` | Disable SSL certificate check |
| `-d` | Enable verbose/debug output; repeat for more detail. |
| `-D` | Run as a daemon in the background. |
| `-F` | Run daemon mode in the foreground, suitable for systemd. |
| `-h` | Display help. |
| `-n` | Ignore proxy environment variables. |
| `-M directory` | Write Prometheus metrics files (`httpdate.prom`, `ntpd.prom`) to this directory. |
| `-p precision` | Set precision from 1 to 9; default is 3. |
| `-P proxy` | Use an HTTP proxy, for example `http://proxy:port`, `http://username:password@proxy:port`, or `host:port`. |
| `-s` | Set the system time immediately. |
| `-S` | Run a minimal NTP server; requires daemon mode. |
| `-t` | Disable time sanity check, default limit is 1000 s, and disable SSL certificate verification while the check is disabled, since a wrong clock makes certificates look invalid. Needed when the RTC/CMOS clock is missing or broken and the clock boots at epoch 0; in daemon mode the clock is then also stepped on the first round, without waiting for a confirming round. Both checks are re-armed when the clock is stepped or measured in sync. |
| `-v` | Display version information. |
| `-x` | Adjust time and clock frequency to compensate for drift; requires daemon mode. Offsets larger than 1 s step the clock. |

Examples:

```sh
# Query servers and report the estimated offset without changing the clock
httpdate example.com

# Set the system clock immediately
sudo httpdate -s http://example.com

# Run continuously in the foreground with drift correction
httpdate -Fx -p8 https://example.com

# Also serve time to NTP clients on the local network
sudo httpdate -FS https://example.com https://example.net

# Run through a proxy server
httpdate -P 'http://username:password@proxy.example.net:8080' \
         https://www.example.com

# Alternatively, configure the proxy through environment variables
export https_proxy='http://username:password@proxy.example.net:8080'
httpdate https://www.example.com
```

The program also honors libcurl's standard proxy environment variables, including `http_proxy`, `https_proxy`, `HTTP_PROXY`, and `HTTPS_PROXY` where supported by libcurl.

If the username or password contains reserved URI characters such as `@`, `:`, `/`, or `#`, they should be URL-encoded.

## NTP server

With `-S`, httpdate runs a minimal NTP server that serves the synchronized local time to NTP clients. This is useful on networks where NTP is blocked upstream: httpdate synchronizes over HTTP(S), and local clients can sync from it via NTP. The option is only available in daemon mode (`-D` or `-F`), since the NTP server needs a continuously synchronized clock. Binding NTP port 123 requires root or the `CAP_NET_BIND_SERVICE` capability.

The NTP server is compiled in by default. Build with `make WITH_NTP=0` to exclude it; the `-S` option is then unavailable.

## Prometheus metrics

With `-M <dir>`, httpdate writes Prometheus metrics to the given directory, in the textfile format expected by node_exporter's textfile collector:

- `httpdate.prom`: the last measured offset, resolution, round trip time and the number of valid servers, written after every poll.
- `ntpd.prom` (only with `-S`): NTP request counters for answered, ignored and dropped requests, flushed at most once every 10 seconds.

Files are written atomically (temporary file plus rename), so collectors never read a partial file.

Metrics are compiled in by default. Build with `make WITH_METRICS=0` to exclude them; the `-M` option is then unavailable.

## Troubleshooting

- **The service cannot adjust the clock:** confirm that the unit grants `CAP_SYS_TIME` and inspect `journalctl -u httpdate.service`.
- **The NTP server cannot bind port 123:** confirm that the unit grants `CAP_NET_BIND_SERVICE` (or that the service runs as root), and that nothing else is already listening on UDP port 123 (check with `ss -ulpn | grep :123`).
- **No suitable servers are available:** check DNS, network access, proxy settings, and whether the configured servers return a valid HTTP `Date` header.
- **The time estimate is inaccurate:** Accuracy depends on server quality, network latency, and the precision setting. On networks where NTP is available, dedicated time-synchronization solutions such as `chrony`, `OpenNTPD`, `ntpd`, or `ntpd-rs` are generally preferable.
- **Proxy authentication fails:** verify the proxy URL format, ensure credentials are correct, and URL-encode reserved characters in usernames or passwords. You can also configure proxy settings through the standard `http_proxy` or `https_proxy` environment variables.
- **The service does not start:** check the executable path and permissions, then run `/usr/local/sbin/httpdate -h` to verify the installed binary.

## License

`httpdate` is licensed under the GPL-2.0-or-later, the same license as its predecessor `htpdate`. See [LICENSE](LICENSE) for details.
