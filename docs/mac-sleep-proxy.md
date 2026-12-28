# Wake a MacBook on Wi-Fi

The Pi runs a Bonjour Sleep Proxy built from [Apple's published mDNSResponder source](https://github.com/apple-oss-distributions/mDNSResponder/tree/d4658af3f5f291311c6aee4210aa6d39bda82bbe), not Apple TV or HomePod firmware. It advertises `_sleep-proxy._udp.local.`, accepts a DNS UPDATE lease from the configured Mac, and answers ARP and Bonjour for it while it sleeps. Accessing a registered service such as SSH triggers a unicast Ethernet wake frame. Unlike broadcast-only Wake-on-LAN, the unicast frame does not depend on the sleeping Wi-Fi client having the AP's current group key.

The Ethernet port on the Pi and the Mac's Wi-Fi must share a trusted IPv4 LAN with multicast and client-to-wired traffic allowed. The proxy claims only the configured IPv4 address and checks the Wi-Fi MAC in the lease. Bonjour leases are not cryptographically authenticated. There is no public ingress; use Tailscale or SSH over the private VPN.

## Configure and deploy

1. On the Mac, set **System Settings > Battery > Options > Wake for network access** to **Only on Power Adapter** (or **Always**, if offered), and plug it in for the first test. Remote Login is not required for the Shortcut. If you also want SSH access, enable **Remote Login** for the intended account and keep it behind the LAN/private VPN.
2. Set the home Wi-Fi network's **Private Wi-Fi Address** to **Fixed**, and reserve its IPv4 address in DHCP using the on-wire Wi-Fi MAC shown by the router. If you change either address, update the Secret and restart the proxy.
3. Create the Secret in the k3s `default` namespace with those addresses:

   ```sh
   kubectl -n default create secret generic mac-sleep-proxy-client \
     --from-literal=ipv4="$MAC_WIFI_IPV4" \
     --from-literal=mac="$MAC_WIFI_MAC"
   ```

4. Set the GitHub Actions repository variable `MAC_SLEEP_PROXY_ENABLED` to `true` and run **Home Automation CI CD** on `main`. The workflow builds the arm64 image on GitHub, then the self-hosted runner imports it into k3s on the `floor=eg` Pi before the Helm upgrade. The runner must run on that node and be able to run `sudo -n k3s ctr`. The proxy uses `eth0` by default; set `macSleepProxy.interface` for a different LAN interface. Keep UDP port `62453` free on that interface; the proxy uses a fixed port so cached Bonjour records remain valid across restarts.

## Wake it from an iOS Shortcut

1. Before enabling the webhook, create its Kubernetes Secret. Run this only for initial setup; keep the token private.

   ```sh
   openssl rand -hex 32 | tr -d '\n' |
     kubectl -n default create secret generic mac-sleep-proxy-webhook --from-file=token=/dev/stdin
   ```

2. Set the GitHub Actions repository variable `MAC_SLEEP_PROXY_WEBHOOK_ENABLED` to `true` and run the deployment workflow, or set `macSleepProxy.webhook.enabled=true` on a manual Helm upgrade. The Tailscale operator serves HTTPS on the tailnet only (no Funnel) and forwards to TCP `62454` on the Pi. Keep that backend port private; it is plain HTTP on the trusted LAN and the listener binds to the Pi's configured LAN IPv4 address, which must also be the pod IP.
3. Get the actual hostname and copy the token to your clipboard on the Mac:

   ```sh
   kubectl -n default get ingress mac-sleep-proxy-tailscale \
     -o jsonpath='{.status.loadBalancer.ingress[0].hostname}{"\n"}'
   kubectl -n default get secret mac-sleep-proxy-webhook \
     -o jsonpath='{.data.token}' | base64 -D | pbcopy
   ```

4. Connect the iPhone to Tailscale. In Shortcuts, add **Get Contents of URL** for `https://<hostname>/wake`. Set **Method** to **POST** and add the header **Authorization** with value `Bearer <token>`. Leave the request body empty (an empty JSON object also works). Do not put the token in the URL or share the Shortcut with its token embedded.

A `202` with `wake_scheduled` means the proxy queued a wake using an active lease. With no lease, it sends a unicast wake frame to the configured Wi-Fi MAC and schedules two retries at 300 ms intervals; `202` with `wake_sent` confirms the first send. Neither response confirms that the Mac woke. `503` with `wake_send_failed` means the first frame could not be sent; `401` means the token is missing or incorrect.

## Wake it from outside the house

On your remote client, use your existing VPN connection to the Pi. Explicitly request wake through the Pi, then use it as an SSH jump host. Use the Mac's reserved IPv4 address rather than a tailnet IP assigned to the Mac itself:

```sh
ssh "$PI_SSH_DESTINATION" 'kubectl -n default exec deploy/mac-sleep-proxy -- /mac-sleep-proxy -wake'
ssh -o ConnectTimeout=20 -J "$PI_SSH_DESTINATION" "$MAC_USER@$MAC_WIFI_IPV4"
```

The first command requires access to `pods/exec`; the proxy accepts it only from node root. Like the Shortcut, it prefers an active lease and otherwise sends a direct wake. Explicit wake avoids depending on the Pi receiving its own proxy ARP replies. A second machine on the same LAN can still try waking the Mac by opening a registered service directly.

Let the Mac sleep while plugged in, then run the commands. An initial SSH connection may time out during wake; try it again. A network wake can start SSH without turning the display on or unlocking the Mac, but may also be only a brief dark wake.

On the Mac, `dns-sd -B _sleep-proxy._udp local` should list `Pi Wi-Fi Sleep Proxy` before sleep, but discovery does not mean the Mac will delegate. On the Pi, `kubectl -n default logs deploy/mac-sleep-proxy` shows `Accepted Sleep Proxy registration` if it receives a lease and `Sent unicast Wi-Fi wake frame` when it sends a frame. Check `pmset -g log` for a Wi-Fi dark wake, and check the service you need separately: a brief dark wake does not establish that an app such as T3 will reconnect or stay online. Battery operation, a closed lid, and long sleep should be tested separately; a shut-down Mac or one that has left Wi-Fi cannot be woken this way.
