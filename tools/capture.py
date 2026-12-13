#!/usr/bin/env python3
"""
M1 抓包脚本 —— 把打印机推送的原始 JSON 存成文件，方便事后查字段

用法：
    python tools/capture.py COM3 120
                            ^^^^  ^^^
                            串口  抓多少秒

产出：
    dump/serial.log          完整串口日志（含调试行）
    dump/report-001.json     每一条报文单独一个文件
    dump/index.txt           每条报文的序号/时间/大小清单

为什么要单独存文件：一条 pushall 响应十几 KB，
直接在终端里滚过去就看不全了，复制粘贴也容易断。
"""

import os
import re
import sys
import time

try:
    import serial
except ImportError:
    sys.exit("缺少 pyserial：pip install pyserial")


BEGIN_RE = re.compile(rb"---BEGIN_REPORT (\d+)---")
END_TAG = b"---END_REPORT---"


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        sys.exit(1)

    port = sys.argv[1]
    seconds = float(sys.argv[2]) if len(sys.argv) > 2 else 60.0

    out_dir = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "dump")
    os.makedirs(out_dir, exist_ok=True)

    log_path = os.path.join(out_dir, "serial.log")
    index_path = os.path.join(out_dir, "index.txt")

    ser = serial.Serial(port, 115200, timeout=0.2)
    print(f"[capture] {port} 115200，抓 {seconds:.0f} 秒 -> {out_dir}")

    buf = bytearray()
    count = 0
    t_end = time.time() + seconds

    log_f = open(log_path, "ab")
    idx_f = open(index_path, "a", encoding="utf-8")

    try:
        while time.time() < t_end:
            chunk = ser.read(4096)
            if not chunk:
                continue
            buf.extend(chunk)
            log_f.write(chunk)
            log_f.flush()

            # 从缓冲里把完整报文抠出来
            while True:
                m = BEGIN_RE.search(buf)
                if not m:
                    # 没报文头就只留尾巴，避免缓冲无限涨
                    if len(buf) > 8192:
                        del buf[:-4096]
                    break

                e = buf.find(END_TAG, m.end())
                if e < 0:
                    break  # 报文还没收完，等下一轮

                payload = bytes(buf[m.end():e]).strip(b"\r\n")
                head = bytes(buf[:m.start()])

                # 报文前面的调试行也回显一下，方便看是第几条
                text = head.decode("utf-8", "replace").strip()
                if text:
                    print(text)

                count += 1
                name = f"report-{count:03d}.json"
                with open(os.path.join(out_dir, name), "wb") as f:
                    f.write(payload)
                idx_f.write(f"{name}\t{time.strftime('%H:%M:%S')}\t{len(payload)} B\n")
                idx_f.flush()

                print(f"[capture] #{count} {len(payload)} B -> {name}")

                del buf[:e + len(END_TAG)]

    except KeyboardInterrupt:
        print("\n[capture] 手动中断")
    finally:
        ser.close()
        log_f.close()
        idx_f.close()
        print(f"[capture] 结束，共 {count} 条，文件在 {out_dir}")


if __name__ == "__main__":
    main()
