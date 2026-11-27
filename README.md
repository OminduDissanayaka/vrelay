# vrelay

ඔයාගේ VPS ටික එකම encrypted mesh එකකට සම්බන්ධ කරන TCP relay එකක් (C++, static binary).
Cloudflare Worker එක කරන්නේ VPS හඳුන්වා දීම විතරයි. Relay වෙන data Worker හරහා යන්නේ නෑ.

```
        Cloudflare Worker  (name, IP, port ලැයිස්තුව විතරයි)
          ↑        ↑        ↑
        VPS sg ⇄ VPS jp ⇄ VPS us     (TLS 1.3, කෙලින්ම)
```

## 1. Secret එක හදන්න (එක පාරක්)

```bash
./vrelay genkey                                # mesh secret - ආරක්ෂිතව තියාගන්න
VRELAY_SECRET=<secret> ./vrelay signal-key     # Worker එකට දෙන key එක
```

Worker එකට යන්නේ `signal-key` එක විතරයි. ඒකෙන් traffic කියවන්න හෝ node එකක් වගේ පෙනී ඉන්න බෑ.
Mesh secret එක Worker එකට දාන්න එපා.

## 2. Worker එක deploy කරන්න (ඔයාගේ PC එකෙන්)

```bash
cd worker
npx wrangler login
npx wrangler deploy
npx wrangler secret put SIGNAL_KEY      # signal-key output එක paste කරන්න
```

ලැබෙන `https://vrelay-signal.<account>.workers.dev` link එක තියාගන්න.

## 3. හැම VPS එකකම install කරන්න

`vrelay` binary එක x86_64 Linux සඳහායි. ARM VPS එකක නම් එතනම build කරන්න:
`apt install -y g++ libssl-dev && ./build.sh`

```bash
sudo ufw allow 7700/tcp        # provider firewall එකෙත් open කරන්න

# US VPS
sudo ./install.sh us https://vrelay-signal.<account>.workers.dev

# JP VPS
sudo ./install.sh jp https://vrelay-signal.<account>.workers.dev

# SG VPS: local port 8080 -> jp -> us -> us එකේ port 80
sudo ./install.sh sg https://vrelay-signal.<account>.workers.dev -L 0.0.0.0:8080=jp,us/127.0.0.1:80

journalctl -u vrelay -f        # "peer us UP" කියලා පෙනිය යුතුයි
```

හැම VPS එකකටම වෙනස් නමක් දෙන්න. අලුත් VPS එකක් add කළාම අනිත් ඒවා තත්පර 30ක් ඇතුළත ඒක හඳුනාගන්නවා.

## Forward (`-L`) rules

`-L [bind:]localport=node[,node...]/host:port`

| උදාහරණය | තේරුම |
|---|---|
| `-L 2222=us/127.0.0.1:22` | මේ VPS එකේ 127.0.0.1:2222 → us එකේ SSH |
| `-L 0.0.0.0:443=us/127.0.0.1:443` | Public port 443 → us එකේ 443 |
| `-L 0.0.0.0:443=jp,us/127.0.0.1:443` | jp හරහා us එකට (2 hops) |

- `bind` නොදුන්නොත් port එක open වෙන්නේ 127.0.0.1 වල විතරයි.
- Forward එකක් පස්සේ වෙනස් කරන්න: `/etc/vrelay.env` edit කරලා `sudo systemctl restart vrelay`.
- Exit node එක default ඉඩ දෙන්නේ තමන්ගේම localhost services වලට විතරයි.
  වෙන target එකකට නම් **exit node එකේ** `--allow host:port` දෙන්න. `--allow any` දැම්මොත්
  secret එක තියෙන ඕන node එකකට එතනින් ඕන තැනකට යන්න පුළුවන්.

## Speed වැඩි කරන්න (හැම VPS එකකම)

```bash
cat <<EOF | sudo tee /etc/sysctl.d/99-vrelay.conf
net.core.default_qdisc=fq
net.ipv4.tcp_congestion_control=bbr
net.core.rmem_max=67108864
net.core.wmem_max=67108864
net.ipv4.tcp_rmem=4096 131072 67108864
net.ipv4.tcp_wmem=4096 65536 67108864
EOF
sudo sysctl --system
```

## සීමාවන්

- **TCP විතරයි.** UDP (WireGuard, Hysteria, සමහර games) යන්නේ නෑ.
- Route එක ඔයා තෝරන්න ඕන. වේගවත්ම path එක auto තෝරන්නේ නෑ.
- VPS අතර connection සඳහා public IPv4 ඕන. IP එක වැරදියට පෙනුනොත් `--advertise <ip>` දෙන්න.
- Port 7700 firewall එකෙන් ඔයාගේ VPS IP වලට විතරක් සීමා කළොත් වඩා ආරක්ෂිතයි.
- එක VPS එකක secret එක leak වුණොත් අලුත් එකක් හදලා Worker එකේ සහ හැම VPS එකකම මාරු කරන්න.
- Cloudflare free plan: Durable Object requests දිනකට 100,000යි. Default 30s interval එකට
  එක VPS එකක් දිනකට 2,880ක් යවනවා, ඒ නිසා VPS 30ක් විතර දක්වා ඇති.
