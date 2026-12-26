# verbs3

A small, fast command-line client for **S3 over RDMA**. It uploads and downloads S3 objects with the
payload moving by RDMA instead of TCP, and it shows you what that gives you.

- `check` proves that RDMA really works, in both directions, byte for byte
- `cp` and `sync` move files
- `bench` measures the network path without a disk, and `--compare` puts RDMA and TCP side by side

It is one file. You don't need CUDA, a GPU or a compiler.

## Quick start

Download the archive from [Releases](https://github.com/blakegolliher/verbs3/releases), then:

```bash
tar -xzf verbs3-*-linux-x86_64.tar.gz && cd verbs3-*-linux-x86_64

aws configure --profile s3rdma               # or export AWS_ACCESS_KEY_ID and AWS_SECRET_ACCESS_KEY
export AWS_PROFILE=s3rdma
export AWS_ENDPOINT_URL=http://s3.example.com

./verbs3 check s3://mybucket/test/             # does RDMA work?
./verbs3 bench s3://mybucket/test/ --compare   # what does it give me?
```

```bash
./verbs3 cp ./big.file s3://mybucket/test/big.file
./verbs3 cp s3://mybucket/test/big.file ./copy
./verbs3 sync ./dir s3://mybucket/test/dir/
```

`check` and `bench` delete the objects they create. verbs3 never falls back to TCP on its own. If RDMA
doesn't work, it stops and says why.

Let the endpoint name resolve to **all** addresses of the object store, or list several endpoints
separated by commas. verbs3 spreads its connections across all of them.

## Requirements

- **x86_64 Linux** with glibc 2.28 or later: RHEL, Rocky or Alma 8 and later, Ubuntu 20.04 and later
- **A ConnectX-5 or later NIC**, which has the DC transport, with RoCE v2 and an IPv4 address
- **The RDMA packages of your distribution**: `dnf install rdma-core libibverbs` or
  `apt install ibverbs-providers`
- **Enough locked memory** for the buffers (`ulimit -l`). By default that is up to 9 GiB for each NIC, because every
  NIC locks the buffers once more. With less, verbs3 has fewer requests in flight, and says so.
- **An object store with S3 over RDMA** that accepts the `x-amz-rdma-token` header (see
  [The protocol](#the-protocol)), enabled for the bucket, and a network set up for RoCE. Client and server must
  use the same MTU.

## Measured results

`verbs3 bench --compare` with default settings (64 requests of 128 MiB in flight),
median of three runs of 10 seconds per phase, December 2026:

| | RDMA PUT | RDMA GET | TCP PUT | TCP GET |
|---|---:|---:|---:|---:|
| Throughput (GB/s) | 24.33 | 23.50 | 24.78 | 24.75 |
| Share of the 200 Gb/s link | 97% | 94% | 99% | 99% |
| CPU cores, whole machine | 0.01 | 0.24 | 5.42 | 9.32 |
| Latency p50 (ms) | 350 | 260 | 189 | 190 |
| Latency p99 (ms) | 431 | 811 | 1322 | 806 |

- **RDMA's gain here is CPU time, not throughput.** One client fills its link either way. TCP needs 5 to 9 cores
  for that.
- **With two NICs** (`--nics`, 128 requests), RDMA moved 29.8 GB/s up and 32.0 GB/s down, and TCP 29.7 and 47.6.
  RDMA downloads were limited by the server side of this setup: one server address delivers 11 to 14 GB/s
  over RDMA, and more over TCP.
- **After a pause, uploads can start slower.** When it had received no large uploads for about 6 minutes, the server
  tested here took them at only 60% of the speed for the first second, over RDMA and TCP alike. So `bench` warms
  up for 3 seconds before it measures each phase.
- **With files, the disk decides.** Uploads ran at 4.6 GB/s and downloads at 1.45 GB/s on an NVMe drive that `fio`
  measured at 4.9 GB/s for reads and 1.5 GB/s for writes.

**Tested with:** ConnectX-7, 200 Gb/s, RoCE v2, RDMA MTU 4096, Ethernet MTU 9000; AMD EPYC 9555P; Rocky Linux 9.6;
one S3 object store with 6 addresses, plain HTTP. That is a single client and a single cluster, so treat the
numbers as an example and run `bench` on your own. The binary also starts in clean containers of Rocky 8 and 9
and Ubuntu 22.04 and 24.04, but was not tested with a NIC there, except on Rocky 9.

## How it works

The client registers a memory buffer with the RDMA NIC and gets a token that describes it. It then
sends an ordinary signed S3 request with that token in a header and **no payload**. The *server*
performs the RDMA operation on the client's memory: RDMA READ for an upload, RDMA WRITE for a
download. The client's CPU doesn't copy the data. For a download it only stamps a few places in the buffer, to notice
data that never arrived ([why](#what-counts-as-success)).

```
  verbs3                                             object store
    |  PUT /bucket/key   x-amz-rdma-token: ...   (TCP)    |
    |---------------------------------------------------->|
    |  <==============  RDMA READ of the buffer  ======== |
    |  200 OK            x-amz-rdma-reply: 200    (TCP)   |
    |<----------------------------------------------------|
```

PutObject, UploadPart and GetObject (including ranges) use RDMA. Everything else is plain HTTP. So is a transfer of an
empty object, because it has no data that RDMA could move.

A download in several parts must not mix two versions of an object. So every part asks for the ETag that the object
had at the start (`If-Match`), and the server has to answer with that ETag and with a `Content-Range` that states
exactly the requested bytes. If it can't, the download fails and the old file stays. An object that fits in one
`--part-size` needs none of this, because there is only one request.

### The protocol

It is the protocol that NVIDIA introduced with cuObject, and that several object stores support. Published
descriptions:

- NVIDIA, [Technical Specifications and Protocols](https://docs.nvidia.com/gpudirect-storage/cuobject/technical-specifications-and-protocols.html):
  the flow of a request, the headers, and the DC transport
- SeaweedFS, [Protocol & Configuration Reference](https://seaweedfs.com/docs/reference/s3_rdma/): the fields of the
  token, the reply headers, and the direction of the transfers

The S3 client and the token code in verbs3 were written from these descriptions and from AWS's documentation of
[Signature Version 4](https://docs.aws.amazon.com/AmazonS3/latest/developerguide/sig-v4-header-based-auth.html). Where
they leave a detail open, such as the width of the token's fields, verbs3 does what existing clients do.

The RDMA side works directly on `libibverbs` and `mlx5dv`: it opens a DC target on the NIC and registers the
buffers. verbs3 contains no code by NVIDIA, and is **not affiliated with or endorsed by NVIDIA**.

## Commands and options

```
verbs3 check s3://bucket/prefix/
verbs3 cp    <file> s3://bucket/key
verbs3 cp    s3://bucket/key <file>
verbs3 sync  <dir> s3://bucket/prefix/
verbs3 bench s3://bucket/prefix/ [--compare]
verbs3 --version
```

| Option | Meaning |
|---|---|
| `--endpoint URL` | `http(s)://host[:port]`, or a comma-separated list. Default: `AWS_ENDPOINT_URL_S3`, `AWS_ENDPOINT_URL`, then the profile. |
| `--profile NAME` | AWS profile. Default: `AWS_PROFILE`. Keys in the environment are used if no `--profile` is given. |
| `--region NAME` | Region for signing. Default: `AWS_REGION`, `AWS_DEFAULT_REGION`, the profile, then `us-east-1`. |
| `--transport rdma\|tcp` | Default `rdma` |
| `--threads N` | Worker threads, at most. 1 to 1024. Default 8, or fewer if memory is short. |
| `--concurrency N` | Requests in flight **per thread**, at most. 1 to 1024. By default 8 to 32: more for smaller parts, fewer if memory is short. |
| `--part-size SIZE` | Part size for uploads, range size for downloads, request size for `bench`. Default 128M. At least 5M, for `bench` 4K, and at most 4 GiB - 64 KiB. `K`, `M`, `G` and `T` are powers of 1024. |
| `--skip-unchanged` | `sync`: skip files whose remote copy has the same size and is newer |
| `--compare` | `bench`: run RDMA, then TCP. Not together with `--transport tcp`. |
| `--duration SEC` | `bench`: length of each phase, after 3 seconds of warm-up. 1 to 86400. Default 10. |
| `--insecure` | Skip TLS certificate checks |
| `--nics LIST` | Spread the work over these NICs, such as `mlx5_0,mlx5_1`, or their IPv4 addresses. Default: the NIC that the route to the server uses. |
| `--traffic-class N` | RoCE traffic class, if the system doesn't set one. 0 to 255. See below. |
| `--dc-key KEY` | Must match the server's. Default `0xffeeddcc`. |
| `-v`, `-vv` | Explain the RDMA side. `-vv` adds the full headers. |
| `-h`, `--help` | Print all options. |

The files with the profiles are those of the AWS command line: `~/.aws/credentials` and `~/.aws/config`, unless
`AWS_SHARED_CREDENTIALS_FILE` or `AWS_CONFIG_FILE` name others. verbs3 needs access keys that are written there or in
the environment (`AWS_ACCESS_KEY_ID`, `AWS_SECRET_ACCESS_KEY` and, for temporary ones, `AWS_SESSION_TOKEN`). It can't
get them by SSO, from a role, from a `credential_process` or from the machine that it runs on. It also ignores the
variables for proxies, such as `http_proxy`.

Values follow after a space or `=`. An option that the command doesn't have, or that contradicts another one, is an
error, and then verbs3 sends nothing. `check` has only the options for the connection and for RDMA, and `-v`.

Every request in flight has a buffer of its own. So memory use is threads × concurrency × part size, in whole
2 MiB pages. RDMA also locks this memory, once for every NIC. When an RDMA request fails, there is one more buffer for
a moment, because its next attempt gets a new one before the old one ends.

- **If the job is small**, both numbers get smaller, also if you set them: there are never more threads than parts, and
  each thread has only as many requests in flight as it takes to work on all parts at once. All threads get the same
  number of buffers, so a few can stay unused, but always fewer than there are threads. For example, 9 parts of 128 MiB
  take 8 × 2 buffers, which are 2 GiB, and 7 of them stay unused.
- **If memory is short**, verbs3 takes less of what you didn't set, and prints a note. If what you did set doesn't fit,
  it refuses to start.
- **In a container with a memory limit** of its own, verbs3 doesn't see that limit, only the memory of the host. Set
  `--threads`, `--concurrency` or `--part-size` there, so that the buffers fit.

**`cp`** uses a single PUT for files up to one part and a multipart upload above that. It raises the part
size if a file would need more than 10,000 parts. Downloads go to a temporary name and are renamed when
they are complete.

- If the target ends in `/` or is only a bucket, the name of the file is added. So is the name of the object, if the
  target of a download is a directory.
- A download that replaces a file makes a new one, with the permissions of any new file.
- The temporary name is the final one with `.verbs3-` and 16 hexadecimal digits behind it. If you end verbs3 with a
  second Ctrl-C, or the system does, such a file can be left. Nothing uses it any more, so you can delete it.

**`sync`** uploads every regular file and keeps relative paths. It never deletes anything in the bucket.
It doesn't follow symlinks below the directory, also not one that takes the place of a file or a directory while it
runs, and it lists everything it skipped. At the end it lists the prefix and
checks the size of every object. `--skip-unchanged` looks only at size and date, not at the contents. If in doubt, for
example because both dates are the same second, it uploads the file. But a newer object with the same size is no proof
that it has the contents of the file, see the next paragraph.

**A file that changes while it is being uploaded** ends `cp` and `sync` with an error, also if only its permissions
change or it gets another name. If verbs3 notices it before the object is stored, there is no new object, because that
could be a mix of both versions. Otherwise the object has the file's content from before the change. verbs3 looks for
the last time after the server has stored the object, or after an error if the server may have stored it. A file that
has data although its size says that it is empty, such as those in `/proc`, is an error, too.

Such an object is newer than the change that it lacks, so `--skip-unchanged` would skip the file from then on. The error
names the file and the object. Stop what writes to the file, and then upload it again: with `cp`, or with `sync` without
`--skip-unchanged`. **A script that repeats a `sync` after an error has to leave out `--skip-unchanged`**, whatever the
error was. The same goes after Ctrl-C, and if verbs3 was killed and couldn't say anything.

**`bench`** uploads objects from memory, and then downloads those that it uploaded. After the warm-up it counts the
requests whose complete reply arrives in the measured time, and nothing else. Latencies are those of the last attempt
of a request; p50 and p99 are nearest ranks, exact to half a percent. `n/a` means that there was nothing to measure.
The objects together have up to 16 GiB, or more if two for each request in flight need more. With small requests these
are many: up to 4.2 million of 4 KiB. All of them get deleted at the end, which also takes its time.
With `--compare`, RDMA and TCP get the same number of request slots, the same request size and the same time, one after
the other. How many requests each completes in that time is the result. It doesn't show the best that each could do with
settings of its own.

**`check` and `bench` need a bucket without versioning.** In one that keeps old versions, deleting their objects
would leave all of the data behind. So they refuse to start there, also if versioning is suspended. If they may not
ask for it, they print a warning that names the prefix where old versions can be left, and go on.

**On errors**, verbs3 retries transient failures up to three times, each time with a fresh token. On Ctrl-C, SIGTERM or
a fatal error it stops, aborts open multipart uploads, and says which ones are left and why if it can't. `bench` and
`check` still delete their objects then. A second Ctrl-C ends it at once, without any of that. Closing the terminal
does the same as the first one, unless `nohup` prevents it. The exit code is 0 only if everything worked, 130 after
Ctrl-C, SIGTERM or SIGHUP, 2 for a missing or unknown command, and otherwise 1.

**Time limits.** A transfer may take as long as it needs, as long as data moves. Without RDMA, a request fails if the
server is silent for 60 seconds. With RDMA there is nothing to see until the answer arrives. So the limit is the time
that all buffers together need at 100 MB/s, plus 60 seconds: for the 8 GiB of the default settings that is 2.4 minutes.
For the last step of a multipart upload the server has 10 minutes. A connection has to be there within 5 seconds.

**Permissions**: `cp` and `sync` read, write and abort uploads of the objects that they are asked to move, and `sync`
lists the prefix. `check` and `bench` also delete their objects and read the versioning of the bucket. Two more requests
may be denied, and then only a detail is missing. After a failed multipart upload, `cp` and `sync` list its parts to see
whether the abort removed all of them. `bench` opens its connections with HEAD requests for the bucket.

**If the answer to the last step of a multipart upload gets lost**, the server may or may not have completed it, and
an object with that name can be an older one. verbs3 says so, exits with an error, and leaves the object and the
upload as they are. The message has the upload ID. If the answer to the first step is lost, or is about another object,
an empty unfinished upload can be left whose ID verbs3 doesn't know or can't trust. It says that, too, and uses no such
ID for anything.

**Traffic class.** On uploads the payload leaves *this* NIC, as the answer to the server's RDMA READ. So its
priority is decided here, and it must be the lossless one. If the administrator has set a traffic class for
RDMA on the NIC (`/sys/class/infiniband/<nic>/tc/1/traffic_class`), the driver applies it to every program, and
nothing can or needs to be done here. Otherwise ask which value your network expects, and set it with
`--traffic-class`. The default is 0. `-v` shows the value and where it came from.

**Several NICs.** Each connection sends its HTTP requests and receives its RDMA data through the same NIC.
Every NIC needs its own IPv4 address with working routing for that source address.

**TLS.** With an `https://` endpoint the requests are encrypted, but RDMA payload never is. If you name several
endpoints, this goes for each of them on its own. The CA certificates are the system's; `AWS_CA_BUNDLE` or
`SSL_CERT_FILE` select another file.

## What counts as success

**The server's word is not enough.** verbs3 accepts an RDMA transfer only if

- the response has `x-amz-rdma-reply` 200, 204 or 206. A server that doesn't know RDMA ignores the token, sees
  an empty PUT and answers `200 OK` with an ETag. The result is an empty object that looks like a success.
- `x-amz-rdma-bytes-transferred` is exactly the size of the request. For uploads the server may leave it out.
- for downloads, **something was written everywhere in the buffer**. When the server's RDMA WRITE fails, it can still
  report success and the full byte count; we saw that in tests that provoke such failures. So verbs3 stamps the buffer
  before the request, with 8 random bytes at every 1008th byte and at its end. Afterwards, no stamp may be left. That
  finds every gap of 1 KiB or more, which is the smallest packet that RDMA can lose with a common MTU. Most of the 0.2
  CPU cores of a download at full speed go there.

The stamps are no checksum. They can't find wrong data, a gap that fits between two of them, or a missing end of less
than 8 bytes. To compare every byte, use `check`, or compare a checksum of the file that you
know from elsewhere.

**Over TCP, not every success of HTTP is enough either.** The status has to say that this very thing is done: 200, 201 or
204 for an upload, 200 for a whole object, 206 and the right range for a part of it, and 200, 204 or 404 for a deletion.
With `202 Accepted`, a server only promises to do it. verbs3 doesn't repeat an upload with that answer, and ends with an
error that says that its result is unknown.

A buffer of a failed request is never used again, because the server might still access it. Deregistering
alone isn't safe: the NIC tends to give the next registration the same key, which makes the old token
valid again. verbs3 moves to a new address, and leaves the old one without access rights.

The HTTP requests and the RDMA data of a connection must use the same NIC, because only then does the reply arrive
after the data. So verbs3 binds every connection to the address of its NIC, and accepts no reply on a connection
that has another one. That is an address and not a cable: with routing by policy, or with a bond, the system
decides which port packets really take. The port counters show it (`-v`).

`cp` and `sync` also check the size of the stored object afterwards. `check` compares every byte, once
over RDMA and once over plain HTTP, and looks at the NIC's counters. If the server says that it is busy (HTTP 429 or
503), `check` asks again. Every other failure of an RDMA request counts at once, because it is no proof if RDMA works
only now and then.

## Reading `-v`

```
PUT test/f part 3: HTTP 200 from 192.0.2.13, 44.0 MiB in 66.80 ms, x-amz-rdma-reply=200
    token: address 0x7f8cd8e00000, length 46137344, rkey 0x2abd9, LID 0, DCT number 0xa88d, GID 00000000000000000000ffffc0000205; server verb (inferred): RDMA READ
```

- **token** is what the server gets to see: where the buffer is, its remote key, and how to reach this NIC
  (DC target number and GID; the LID is 0 on Ethernet).
- **server verb** is inferred from the protocol. The client can't observe which operation the server posts,
  but the counters below show it.
- **Request slots**: every slot has one request at a time, with a buffer of its own. verbs3 prints on average how many
  of them moved data, read or wrote files, waited for one of the I/O threads (16 at most), made control requests, which
  are all others, waited before another attempt, or had nothing to do. That says where the time went, but not what
  would make it faster.
- **NIC counters** cover the whole port for the duration of the run, so other traffic counts too:

| Counter | Meaning |
|---|---|
| `port_xmit_data`, `port_rcv_data` | RDMA bytes sent and received. Plain TCP doesn't count here. |
| `rx_read_requests` | RDMA READs from the server: uploads |
| `rx_write_requests` | RDMA WRITEs from the server: downloads |
| `out_of_sequence`, `packet_seq_err`, `local_ack_timeout_err`, `rnr_nak_retry_err` | Should stay at 0. Anything else means packets were lost or resent. |
| `np_cnp_sent`, `rp_cnp_handled` | Congestion signals. The network asked a sender to slow down. |

## Troubleshooting

| Symptom | Likely cause |
|---|---|
| `the RDMA libraries are not installed` | Install the packages that the message names. |
| `is not an RDMA NIC with a RoCE v2 address` | The route to the endpoint uses another NIC. Check `ip route get <address>`, or choose one with `--nics`. |
| `has several addresses` | Give `--nics` the IPv4 address to use instead of the name. |
| `can't connect from the local address` | The NIC lost its address, or can't reach the server. |
| `the server declined RDMA` | S3 over RDMA isn't enabled for this bucket or this address. |
| `it ignored the RDMA token` | The server doesn't support S3 over RDMA. |
| `NO DATA ARRIVED`, `data seems to be missing` | The RDMA transfer failed. The MTU may differ between client and server: compare `active_mtu` in `ibv_devinfo` with the server. |
| HTTP works, but RDMA requests fail with HTTP 500 or time out | MTU mismatch, wrong `--dc-key`, or a firewall that blocks RoCE (UDP port 4791) |
| `could not register a ... buffer` | The locked memory limit is too low. Check `ulimit -l`. |
| Certificate error | Install the CA certificate on this host, point `SSL_CERT_FILE` to it, or use `--insecure` if you accept the risk. |
| `cp` or `sync` is slower than `bench` | `-v` shows what the request slots did. If many of them read or wrote files, look at the disk. |
| `n/a` for a NIC counter | This NIC or its driver doesn't have the counter, or it was reset. Nothing is wrong with the data. |

## Build from source

This needs GCC 11 or a later version, CMake 3.20, and the development packages of libcurl, OpenSSL and libibverbs.

```bash
scripts/setup.sh                                # lists missing packages; --install installs them
cmake -S . -B build && cmake --build build -j
ctest --test-dir build --output-on-failure -j8  # needs python3 with botocore, but no NIC and no bucket
packaging/build.sh                              # the release archive, in a container
```

Tests against a real bucket and NIC, with more detail at the top of each file:

```bash
tests/store.sh build/verbs3 s3://mybucket/test /scratch/dir sizes big sync interrupt errors retries notoken tls bench
cmake --build build --target faults_test revoked_test soak_test
build/faults_test s3://mybucket/test/           # makes RDMA transfers fail: is every failure noticed?
build/revoked_test s3://mybucket/test/          # late access to the buffer of a failed request
build/soak_test s3://mybucket/test/ 600         # mixed uploads and downloads, every byte verified
```

`CONTRIBUTING.md` describes how the code is organized, formatted and checked, and `RELEASING.md` how a release is made
and tested.

## Limits

- InfiniBand and IPv6 don't work, only RoCE v2 with IPv4. Only x86_64 is tested, arm64 is not.
- `--skip-unchanged` compares the clock of this host with that of the server. If they differ by more than the time
  between a change and the next `sync`, it can miss the change.
- On a bonded NIC verbs3 opens a single DC target, so uploads may use only one of the ports. Not tested.
- No GPU memory. No download of whole prefixes, and no deleting.

## License

Copyright (C) 2026 Blake Golliher ([blakegolliher](https://github.com/blakegolliher)).
Licensed under the [GNU General Public License v3.0 only](LICENSE). The release binary also contains OpenSSL, curl and
the GCC runtime, see `THIRD_PARTY_NOTICES`.

NVIDIA, ConnectX, cuObject and CUDA are trademarks of NVIDIA Corporation.
