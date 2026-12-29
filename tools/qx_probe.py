#!/usr/bin/env python3
"""Mac から QX100 の通信を確かめる（標準ライブラリだけで動く）。

Mac の Wi-Fi を QX100 につないでから実行する:
    python3 tools/qx_probe.py            # カメラを探してライブビューを 5 秒受信
    python3 tools/qx_probe.py --save DIR # 受信した最後の 1 枚を DIR に保存
    python3 tools/qx_probe.py --url http://10.0.0.1:10000/sony/camera
"""
import argparse
import json
import pathlib
import re
import socket
import time
import urllib.request

# カメラとの通信にシステムのプロキシを使わない
OPENER = urllib.request.build_opener(urllib.request.ProxyHandler({}))
FALLBACKS = [
    "http://10.0.0.1:10000/sony/camera",
    "http://192.168.122.1:8080/sony/camera",
    "http://192.168.122.1:10000/sony/camera",
]


def rpc(url, method, timeout=10):
    body = json.dumps({"method": method, "params": [], "id": 1, "version": "1.0"}).encode()
    req = urllib.request.Request(url, body, {"Content-Type": "application/json"})
    with OPENER.open(req, timeout=timeout) as r:
        res = json.load(r)
    print(f"  {method}: {json.dumps(res, ensure_ascii=False)}")
    return res


def local_ips():
    """カメラ側のネットワークにつながっている自分のアドレスを推定する。"""
    ips = {"0.0.0.0"}
    for host in ("10.0.0.1", "192.168.122.1"):
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            try:
                s.connect((host, 9))
                ips.add(s.getsockname()[0])
            except OSError:
                pass
    return ips


def discover():
    msg = (
        "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\n"
        'MAN: "ssdp:discover"\r\nMX: 1\r\n'
        "ST: urn:schemas-sony-com:service:ScalarWebAPI:1\r\n\r\n"
    ).encode()
    for ip in local_ips():
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.settimeout(2)
            try:
                s.bind((ip, 0))
                if ip != "0.0.0.0":
                    s.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton(ip))
                s.sendto(msg, ("239.255.255.250", 1900))
                text = s.recv(2048).decode(errors="replace")
            except OSError:
                continue
        m = re.search(r"^location:\s*(\S+)", text, re.I | re.M)
        if not m:
            continue
        print("SSDP:", m[1])
        with OPENER.open(m[1], timeout=5) as r:
            xml = r.read().decode(errors="replace")
        m = re.search(
            r"X_ScalarWebAPI_ServiceType>camera<.*?X_ScalarWebAPI_ActionList_URL>([^<]+)<", xml, re.S
        )
        if m:
            return m[1].rstrip("/") + "/camera"
    print("SSDP では見つからないので、知られている URL を試します")
    for url in FALLBACKS:
        try:
            rpc(url, "getAvailableApiList", timeout=3)
            return url
        except (OSError, ValueError):
            pass
    return None


def read_exact(r, n):
    data = r.read(n)
    if len(data) != n:
        raise EOFError("ライブビューが切れました")
    return data


def packets(r):
    while True:
        h = read_exact(r, 136)
        if h[0] != 0xFF or h[8:12] != b"\x24\x35\x68\x79":
            raise ValueError(f"想定外のヘッダー: {h[:16].hex()}")
        data = read_exact(r, int.from_bytes(h[12:15], "big"))
        read_exact(r, h[15])
        yield h[1], data


def jpeg_info(d):
    """SOF から (幅, 高さ, プログレッシブか) を読む。"""
    i = 2
    while i + 9 < len(d) and d[i] == 0xFF:
        if d[i + 1] in (0xC0, 0xC1, 0xC2):
            return (
                int.from_bytes(d[i + 7 : i + 9], "big"),
                int.from_bytes(d[i + 5 : i + 7], "big"),
                d[i + 1] == 0xC2,
            )
        i += 2 + int.from_bytes(d[i + 2 : i + 4], "big")
    return None


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    ap.add_argument("--url", help="camera サービスの URL（省略すると探す）")
    ap.add_argument("--seconds", type=float, default=5)
    ap.add_argument("--save", type=pathlib.Path, help="最後の 1 枚を保存するフォルダ")
    args = ap.parse_args()

    url = args.url or discover()
    if not url:
        raise SystemExit("カメラが見つかりません。Mac の Wi-Fi が QX100 につながっているか確かめてください")
    print("camera:", url)
    rpc(url, "getApplicationInfo")
    apis = rpc(url, "getAvailableApiList").get("result", [[]])[0]
    if "startRecMode" in apis:
        rpc(url, "startRecMode")
        time.sleep(3)
    res = rpc(url, "startLiveview")
    if "result" not in res:
        raise SystemExit("startLiveview に失敗しました")

    sizes, others, last = [], 0, None
    try:
        with OPENER.open(res["result"][0], timeout=5) as r:
            print("応答ヘッダー:", dict(r.headers))
            start = time.monotonic()
            for kind, data in packets(r):
                if kind == 1:
                    last = data
                    sizes.append(len(data))
                else:
                    others += 1
                if time.monotonic() - start > args.seconds:
                    break
            elapsed = time.monotonic() - start
    finally:
        rpc(url, "stopLiveview")

    if not sizes:
        raise SystemExit("JPEG を受信できませんでした")
    print(f"JPEG {len(sizes)} 枚 / {elapsed:.1f} 秒 = {len(sizes) / elapsed:.1f} fps（ほかのパケット {others}）")
    print(f"サイズ 平均 {sum(sizes) // len(sizes)} / 最大 {max(sizes)} バイト、(幅, 高さ, progressive) = {jpeg_info(last)}")
    if args.save:
        args.save.mkdir(parents=True, exist_ok=True)
        path = args.save / "liveview.jpg"
        path.write_bytes(last)
        print("保存:", path)


if __name__ == "__main__":
    main()
