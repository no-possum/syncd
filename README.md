# Syncd
![Syncd forwarding CalDAV events from the Jornada 728 to Thunderbird](docs/imgs/jornadasink.jpg)

## The Shoulders of Giants
It's so very important to preface (especially nowadays with all these robots running around) that **none of this code was built from scratch**. Had it not been for the hard work of the [SynCE Project](https://sourceforge.net/projects/synce/) and their efforts to understand how these devices talk, we wouldn't get to preserve, what I feel to be, a very interesting chapter in our technological history. 

Syncd is a new implementation of this protocol orchestration, built for modern Linux systems. 

I now have a much deeper respect for what it is that they accomplished by themselves with only their own minds at their disposals. Attribution can be found in the third-party documentation, and they've more than earned them. 

## Familiarizing with the Architecture 
Windows CE devices would typically communicate through an ActiveSync connection, partnered with a host machine to assist it with networking and system management. A lot of the times, applications would need to be installed through the hosts environment for them to be staged for installation on the device. This is convoluted and obviously attempts to bottle the user into the provided ecosystem.

In short, here's some of the base level things that you can achieve with 'Syncd' as it stands:
* **connects by itself** when you dock the device
* **synchronizes** files, contacts appointments and tasks -- in both directions if you enable it
* **mounts** the device's file-system as an ordinary `fuse` device
* **Shares** your host's internet connection with the device if you want it too 
* **Offers an API** on a local socket with a native C client library
* **Serves** your calendar, tasks and contacts over CalDAV and CardDAV

![The Jornada connected to 'TheOldNet.com' over the PPP-NAT connection](docs/imgs/PPPNAT-ONLINE.jpeg)

```mermaid

flowchart LR
    subgraph HOST["host"]
        CLI["CLI"]
        CLIENT["Applications<br/>libsyncd-client"]
        DAV["CalDAV / CardDAV<br/>Clients"]
    end

    subgraph ENGINE["syncd enghine"]
        direction TB

        subgraph INTERFACE["Interface Layer"]
            API["JSON-RPC API<br/>Unix Domain Socket"]
            DAVS["DAV Server"]
        end

        subgraph CORE["Core Services"]
            SESSION["Device Session<br/>Manager"]
            SYNC["Synchronization<br/>Engine"]
            STORE[("Canonical Store<br/>SQLite + Blob Storage")]
        end

        subgraph PROTOCOLS["Native Protocol Implementations"]
            CONNECT["Connectivity Manager"]
            RAPI["RAPI Stack<br/>Wire · Session · Operations"]
            RRA["RRA Stack<br/>Listener · Protocol · Replication"]
        end

        subgraph DATA["Data Processing"]
            CODEC["Sync Codecs"]
            PIM["PIM Conversion<br/>vCard · iCalendar"]
        end

        API <--> SESSION
        API <--> SYNC
        API <--> STORE
        DAVS <--> STORE

        SESSION --> CONNECT
        SESSION --> RAPI

        SYNC <--> RRA
        SYNC <--> STORE
        SYNC --> CODEC
        CODEC <--> PIM
        CODEC <--> STORE

        RAPI -. "Replication activation" .-> RRA
    end

    subgraph DEVICE["CE Device"]
        CE["Windows CE<br/>Jornada / HPC"]
        CEDCCM["DCCM Service"]
        CERAPI["RAPI Service"]
        CERRA["Remote Replication<br/>Agent"]
        CEDB[("Device Datastores<br/>Files · Contacts · Calendar · Tasks")]

        CE --- CEDCCM
        CE --- CERAPI
        CE --- CERRA
        CERAPI --- CEDB
        CERRA --- CEDB
    end

    CLI --> API
    CLIENT <--> API
    DAV <--> DAVS

    CONNECT <-->|"USB Serial / PPP"| CEDCCM
    RAPI <-->|"TCP 990"| CERAPI
    RRA <-->|"TCP 5678 callback"| CERRA

    classDef interface fill:#dbeafe,stroke:#2563eb,color:#172554
    classDef core fill:#dcfce7,stroke:#16a34a,color:#14532d
    classDef protocol fill:#fef3c7,stroke:#d97706,color:#78350f
    classDef data fill:#f3e8ff,stroke:#9333ea,color:#581c87

    class API,DAVS interface
    class SESSION,SYNC,STORE core
    class CONNECT,RAPI,RRA protocol
    class CODEC,PIM data

```
## Getting up and running
Syncd has been thoroughly tested on a slew of Pi devices running Debian, with some testing done on arch (testing next on MacOS). I'm going to try and have this more cleanly packaged for each of their own corresponding package handlers. Till then -- 

```sh
git clone https://github.com/no-possum/syncd && cd syncd
```

There will be some dependencies you'll want to get the most of the software
```sh
sudo apt install build-essential cmake pkg-config libsqlite3-dev libfuse3-dev ppp fuse3 nftables tzdata
```


There's a `CMakeLists.txt` that will help link everything together. I did also test compiling it the hard way with GCC and raw flags if you want to go a less automated route -- 

```sh
cmake -S . -B build && cmake --build build
```

And a simple `./build/syncd --version` from there should confirm everything's good to go. 

Since we're going to be calling most of these binaries from a system-level daemon that's managing a pppd conneciton, and the udev rules need to be installed for connection stability, `sudo cmake --install build` from the project's root will install syncd at a system level and help install them to the proper locations on the host you're configuring.

Without a config installed and without flags, `Syncd` can't really do a whole lot which is by design. There's a config sample included with the repo. Copy it to `/etc/syncd/syncd.conf` and tweak it to your hearts content. It exposes a lot of the underlying functionality that's baked into this.

```sh
sudoedit /etc/syncd/syncd.conf
```

Now lets get it ready to add the service file. First, we'll want to add the appropriate `syncd` group:

```sh
sudo groupadd syncd && sudo usermod -aG syncd "$USER"          # then log out and in
```

The device shows up in your file manager under `/run/media/<you>/`. The daemon works out who you are from the active desktop login, or from the `syncd` group when you are its only member. On a shared machine you can name the user with `--mount-user NAME` (`sudo systemctl edit syncd`).

The installation will have already installed the necessary service file, so all you need to do is manually reload and up the service.

```sh
sudo systemctl daemon-reload && sudo systemctl enable --now syncd && journalctl -u syncd -f
```

### Connecting a client 
Cradle/Connect your device, listen for the oh-so-satisfying little jingle that confirms it's working, and run --

```sh
syncd status
syncd partnership list
```

This will let you know whether or not the daemon is running, if the device got recognized, and what the device's present partnership status looks like. Device's will (most of the time I think) have 2 slots for partnerships, so if you got a used or second hand device and have never gone through and cleared those out, now would be a good time to at least make one available. 

```sh
sudo syncd partnership delete 1 --yes       # Number defines the slot
```
Now that you have a free slot, you should be set to create the initial partnership with your device --

```sh
sudo syncd partnership create
syncd partnership list
```
The hostname of your computer should now show up in the partnership list in one of the slots. `Syncd` can synchronise without a partnership of its own, but for the integrity of your data store I would make one first to keep straight who owns what (especially if your using multiple devices). 

### Your First Sync
Out of the box, `syncd`'s sync will be set to read only, so nothing you do on the host gets written to the device unless you say so. The mounted folder is separate: it is writable, so changes you make there go straight to the device. Start the daemon with `--fuse-read-only` to prevent that. Once you've gotten your device's partnership set up, you should be clear to run -- 

```sh
syncd sync now
```
In the command output, you'll get a line for each syncing collections; files, contacts, calendar appointments and/or tasks. If you still have your journalctl window open, you'll notice that the daemon recognizes and records when syncs occur and how each performs. Now, you can take a peak at what came across -- 

```sh
syncd-api collections
syncd-api items DEVICE contacts      # DEVICE is your device's name from `syncd devices`
syncd-api get UID                    # one item, using an id from the list above
```

And before we go much further, lets just create a backup real quick so we don't fuck anything up -- 

```sh
sudo syncd-store backup /root/syncd-first-backup
```

### Writing back
Once your satisfied with the results, you can let changes travel now in both directions. In `/etc/syncd/syncd.conf`:

```conf
[sync]
push = true            # send new and changed items to the device
push_pim = true        # ...including contacts, appointments and tasks
push_deletes = false   # leave this off until you're sure you want it
```

Restart the daemon with `sudo systemctl restart syncd` and run another sync with `syncd sync now`. If you'd rather not have to think about it or prefer the daemon initiate the sync for you, set `automatic = true` within the `[services.sync]` group and it will sync every time you dock. 

### Holy Shit its CalDAV
One feature that I'm most proud of is being able to natively sync calendar, tasks and contacts too and from the device along their standard replication streams. Getting started is as simple as enabling the CalDAV server and setting it's associated address in the `syncd` config -- 

```conf
[services.dav]
enabled = true
bind = "0.0.0.0"       # leave as 127.0.0.1 if you only need it on this machine
```

With `0.0.0.0`, anyone on your network could read your password and calendar data in transit, because the connection isn't encrypted. Only do this on a network you trust, and see [Serving the network](docs/SYNCD_DAV.md#serving-the-network) for how to add encryption.

Make yourself a login and restart the service --

```sh
sudo syncd-dav-passwd add NAME
sudo systemctl restart syncd
```

Then, point your calendar app at `http://<whateverthefuck>:8008/dav/`. I've gotten appointments and tasks working through Thunderbird and have been able to export singular VCARDS from contacts as a proof of concept.

## Want TODO
- [ ] A MailSyncing transport helper
- [ ] Containerization with docker
- [ ] Remote Desktop
