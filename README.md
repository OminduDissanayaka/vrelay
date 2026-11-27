# vrelay

### Installation (Ubuntu VPS)

```bash
git clone https://github.com/OminduDissanayaka/vrelay.git
cd vrelay
sudo ufw allow 7700/tcp
sudo ./install.sh <NODE_NAME>
```

#### Examples:

```bash
# Node 1:
sudo ./install.sh node1

# Node 2:
sudo ./install.sh node2

# Node with port forwarding:
sudo ./install.sh sg -L 0.0.0.0:8080=node1/127.0.0.1:80
```

#### Check Logs:

```bash
journalctl -u vrelay -f
```
