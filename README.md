# vrelay

ඔබගේ VPS සර්වර්ස් ආරක්ෂිත encrypted TCP mesh එකකට සම්බන්ධ කරන lightweight relay එකක් (Pre-built Linux x86_64 static binary).

Cloudflare Worker එක (`vrelay-signal.ziggyapp.com.lk`) භාවිත වන්නේ nodes හඳුන්වා දීමට (peer discovery) පමණි. සැබෑ data හුවමාරුව සිදුවන්නේ VPS අතර කෙලින්ම TLS 1.3 හරහාය.

```
       Cloudflare Worker (vrelay-signal.ziggyapp.com.lk)
           ↑                 ↑                 ↑
         VPS 1       ⇄     VPS 2       ⇄     VPS 3     (TLS 1.3 Encrypted Mesh)
```

---

## 🚀 Quick Install (Ubuntu VPS)

Pre-built binary එක repository එක තුළම ඇති නිසා සහ Worker domain එක code එක තුළම hardcode කර ඇති නිසා සරලව run කළ හැක:

### 1. Repository එක Clone කරගන්න:
```bash
git clone https://github.com/OminduDissanayaka/vrelay.git
cd vrelay
```

### 2. Firewall Port Open කරන්න (7700/tcp):
```bash
sudo ufw allow 7700/tcp
```
*(Cloud provider firewall එකක් ඇත්නම් - e.g. Oracle, AWS, Hetzner, DigitalOcean - එහිද Port 7700 Inbound allow කරන්න).*

### 3. Service එක Install කර Start කරන්න:
```bash
sudo ./install.sh <NODE_NAME> [options]
```

#### උදාහරණ:
```bash
# US VPS:
sudo ./install.sh us

# JP VPS:
sudo ./install.sh jp

# SG VPS (Forwarding සමඟ - Local 8080 -> jp -> us -> us එකේ port 80):
sudo ./install.sh sg -L 0.0.0.0:8080=jp,us/127.0.0.1:80
```

> **සටහන:** Install කිරීමේදී **Mesh Secret** එක ඉල්ලූ විට එකම secret එක හැම VPS එකකටම ලබා දෙන්න.

---

## 🔄 Automatic Updates
ඔබ GitHub වෙත අලුත් Release එකක් හෝ code වෙනසක් push කළ විට:
1. **GitHub Actions** මඟින් ස්වයංක්‍රීයව නව static Linux binary එක build කර Release / Repo එකට එක් කරයි.
2. සෑම VPS එකකම ස්ථාපනය කර ඇති **`vrelay-update.timer`** මඟින් සෑම මිනිත්තු 15 කට වරක්ම නව binaries ඇත්දැයි පරීක්ෂා කර, නව binary එකක් හමුවූ වහාම එය auto-update කර service එක restart කරනු ලබයි.

---

## 📊 Status & Service Management

```bash
# Live logs නැරඹීමට:
journalctl -u vrelay -f

# Service status පරීක්ෂා කිරීමට:
sudo systemctl status vrelay

# Auto-update status පරීක්ෂා කිරීමට:
sudo systemctl status vrelay-update.timer

# Restart කිරීමට:
sudo systemctl restart vrelay

# Stop කිරීමට:
sudo systemctl stop vrelay
```

---

## 🔀 Port Forwarding (`-L`) Rules

Format:
`-L [bind:]localport=node[,node...]/host:port`

| උදාහරණය | විස්තරය |
|---|---|
| `-L 2222=us/127.0.0.1:22` | මෙම VPS එකේ 127.0.0.1:2222 → us node එකේ SSH (Port 22) |
| `-L 0.0.0.0:443=us/127.0.0.1:443` | Public port 443 → us node එකේ 443 |
| `-L 0.0.0.0:443=jp,us/127.0.0.1:443` | jp node එක හරහා us node එකට (Multi-hop routing) |

* `bind` IP එක නොදුන්නොත් port එක open වන්නේ `127.0.0.1` (localhost) සඳහා පමණි.
* Forward rules හෝ options පසුව වෙනස් කිරීමට:
  ```bash
  sudo nano /etc/vrelay.env
  sudo systemctl restart vrelay
  ```
* Exit node එකක් මඟින් පිටත target එකකට ඉඩ දීමට නම් exit node එකේ command-line options වලට `--allow host:port` (හෝ `--allow any`) එක් කරන්න.

---

## ⚡ Speed & Latency Optimization (BBR Tuning)

සෑම VPS එකකම TCP throughput සහ speed වැඩි කිරීමට පහත විධානයන් ක්‍රියාත්මක කරන්න:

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
