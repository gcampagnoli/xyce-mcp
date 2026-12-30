#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Drives xyce-mcp over stdio against the installed Xyce: test_server.py PATH/TO/xyce-mcp"""
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
import unittest

SERVER = None

RC = """rc step response
V1 in 0 PULSE(0 1 0 1n 1n 1 2)
R1 in out 1k
C1 out 0 1u
.tran 10u 5m
.measure tran tau when v(out)=0.632
"""


class Client:
    def __init__(self, *args):
        self.p = subprocess.Popen([SERVER, *args], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        self.n = 0

    def request(self, method, params=None):
        self.n += 1
        self.p.stdin.write(json.dumps({"jsonrpc": "2.0", "id": self.n, "method": method,
                                       "params": params or {}}) + "\n")
        self.p.stdin.flush()
        reply = json.loads(self.p.stdout.readline())
        assert reply["id"] == self.n, reply
        return reply

    def call(self, tool, **args):
        result = self.request("tools/call", {"name": tool, "arguments": args})["result"]
        return json.loads(result["content"][0]["text"]), result["isError"]

    def close(self):
        self.p.stdin.close()
        self.p.wait(10)
        self.p.stdout.close()


def vector(plot, name):
    return next(v for v in plot["vectors"] if v["name"] == name)


class ServerTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = os.path.realpath(self.tmp.name)
        self.root = os.path.join(self.dir, "shared")
        os.mkdir(self.root)
        self.c = Client("--root", self.root)

    def tearDown(self):
        self.c.close()
        self.tmp.cleanup()

    def put(self, name, text):
        path = os.path.join(self.root, name)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w") as f:
            f.write(text)
        return path

    def test_protocol(self):
        init = self.c.request("initialize", {"protocolVersion": "2025-06-18"})["result"]
        self.assertEqual(init["serverInfo"]["name"], "xyce-mcp")
        names = [t["name"] for t in self.c.request("tools/list")["result"]["tools"]]
        self.assertEqual(names, ["xyce_info", "simulate", "simulate_file"])
        self.assertIn("error", self.c.request("nope"))
        info, err = self.c.call("xyce_info")
        self.assertFalse(err, info)
        self.assertIn("Xyce", info["version"])

    def test_transient_and_measure(self):
        out, err = self.c.call("simulate", netlist=RC, vectors=["v(out)", "i(v1)"], max_points=20)
        self.assertFalse(err, out)
        plot = out["plots"][0]
        self.assertEqual([v["name"] for v in plot["vectors"]], ["time", "OUT", "V1#branch"])
        self.assertEqual(plot["returned_points"], 20)
        self.assertAlmostEqual(vector(plot, "OUT")["last"], 0.993, places=2)
        self.assertAlmostEqual(out["measurements"][0]["value"], 1e-3, delta=2e-5)

    def test_print_expressions_and_steps(self):
        net = """steps
V1 a 0 1
R1 a b 1k
R2 b 0 {r}
.param r=1k
.step r 1k 2k 1k
.tran 1u 3u
.print tran v(b) {v(a)-v(b)} P(R1)
.measure tran vb max v(b)
"""
        out, err = self.c.call("simulate", netlist=net)
        self.assertFalse(err, out)
        self.assertEqual(len(out["plots"]), 2, out)
        self.assertAlmostEqual(vector(out["plots"][1], "V(B)")["last"], 2 / 3, places=4)
        self.assertIn("P(R1)", [v["name"] for v in out["plots"][0]["vectors"]])
        self.assertEqual([m["step"] for m in out["measurements"]], [0, 1])

    def test_ac_and_noise(self):
        ac = "lp\nV1 a 0 AC 1\nR1 a b 1k\nC1 b 0 1u\n.ac dec 1 1 100\n"
        for net in (ac, ac + ".print ac v(b)\n"):
            out, err = self.c.call("simulate", netlist=net, vectors=["v(b)"])
            self.assertFalse(err, out)
            b = out["plots"][-1]["vectors"][-1]
            self.assertAlmostEqual(b["db"][-1], -1.445, places=2)
        noise = "n\nV1 a 0 AC 1\nR1 a b 1k\nC1 b 0 1u\n.noise V(b) V1 dec 1 1 100\n.end\n"
        out, err = self.c.call("simulate", netlist=noise)
        self.assertFalse(err, out)
        self.assertIn("ONOISE", [v["name"] for v in out["plots"][0]["vectors"]])

    def test_files_and_shared_netlist(self):
        out, err = self.c.call("simulate",
                               netlist="f\n.include lib/r.lib\nV1 a 0 PWL FILE \"v.dat\"\nX1 a r\n.tran 1u 2u\n",
                               files={"lib/r.lib": ".subckt r p\nR1 p 0 1k\n.ends\n",
                                      "v.dat": "0 0\n1u 1\n2u 1\n"})
        self.assertFalse(err, out)
        self.put("p/m.lib", ".model d1 D(is=1e-14)\n")
        self.put("p/v.dat", "0 0\n1e-6 1\n2e-6 1\n")
        net = "f\n.include m.lib\nV1 a 0 PWL FILE \"v.dat\"\nR1 a b 1k\nD1 b 0 d1\n.tran 1u 2u\n"
        path = self.put("p/c.cir", net)
        out, err = self.c.call("simulate_file", path="p/c.cir")
        self.assertFalse(err, out)
        self.assertEqual(sorted(os.listdir(os.path.dirname(path))), ["c.cir", "m.lib", "v.dat"])
        out, err = self.c.call("simulate_file", path=path, save_outputs=True)
        self.assertEqual(out["saved_files"], [os.path.join(self.root, "p", "c.raw")])
        # The added .print noise runs a copy elsewhere: relative files are still found.
        self.put("p/n.cir", "n\n.include m.lib\nV1 a 0 AC 1\nR1 a b 1k\nD1 b 0 d1\n"
                            ".noise V(b) V1 dec 1 1 10\n")
        out, err = self.c.call("simulate_file", path="p/n.cir")
        self.assertFalse(err, out)

    @unittest.skipUnless(shutil.which("mpirun") and (os.cpu_count() or 1) >= 4, "no mpirun or too few cores")
    def test_parallel(self):
        ladder = "ladder\nV1 n0 0 SIN(0 1 1k)\n" + "".join(
            f"R{i} n{i - 1} n{i} 100\nC{i} n{i} 0 10n\n" for i in range(1, 41)
        ) + ".tran 1u 1m\n.measure tran mx max v(n40)\n"
        serial, err = self.c.call("simulate", netlist=ladder, vectors=["v(n40)"])
        self.assertFalse(err, serial)
        for net in (ladder, ladder + ".print tran v(n40)\n"):
            out, err = self.c.call("simulate", netlist=net, vectors=["v(n40)"], processes=2)
            self.assertFalse(err, out)
            self.assertEqual(out["processes"], 2)
            self.assertEqual(len(out["bindings"]), 2, out)
            self.assertAlmostEqual(out["measurements"][0]["value"], serial["measurements"][0]["value"], places=4)
        info, _ = self.c.call("xyce_info")
        out, err = self.c.call("simulate", netlist=RC, processes=100000)
        self.assertEqual(out["processes"], info["max_processes"])

    def test_parallel_timeout_leaves_nothing(self):
        slow = "slow\nV1 a 0 SIN(0 1 1MEG)\nR1 a 0 1k\n.tran 1n 100 0 1n\n.print tran v(a)\n"
        # A TMPDIR of its own: the command lines of its Xyce processes can be told apart.
        os.environ["TMPDIR"] = self.dir
        try:
            c = Client()
        finally:
            del os.environ["TMPDIR"]
        try:
            out, err = c.call("simulate", netlist=slow, timeout_s=3, processes=2)
            self.assertIn("killed", out["error"])
            time.sleep(1)
            left = subprocess.run(["pgrep", "-af", self.dir + "/xyce-mcp[.]"], capture_output=True, text=True).stdout
            self.assertEqual(left, "")
        finally:
            c.close()

    def test_refused(self):
        secret = os.path.join(self.dir, "secret")
        with open(secret, "w") as f:
            f.write("0 0\n")
        head = "x\nR1 a 0 1k\nV1 a 0 1\n.tran 1u 2u\n"
        for line in (".include /etc/passwd", ".include ../secret", f'V2 b 0 PWL FILE "{secret}"',
                     f".print tran file={secret}.new v(a)", "B1 c 0 V={tablefile(\"/etc/passwd\")}",
                     ".lib ~/x.lib tt"):
            out, err = self.c.call("simulate", netlist=head + line + "\n")
            self.assertTrue(err, line)
            self.assertIn("refused", out["error"], line)
        self.put("inner.lib", f'V9 z 0 PWL FILE "{secret}"\n')
        self.put("top.cir", head + ".include inner.lib\n")
        out, err = self.c.call("simulate_file", path="top.cir")
        self.assertIn("refused", out["error"])
        out, err = self.c.call("simulate_file", path=secret)
        self.assertIn("outside", out["error"])
        # Divisions after a parenthesis are not paths.
        out, err = self.c.call("simulate", netlist=head + "B1 c 0 V={(V(a) + 1) / 2}\nB2 d 0 V={(V(a)+1)/2}\nR3 d 0 1k\nR2 c 0 1k\n")
        self.assertFalse(err, out)

    def test_errors_and_timeout(self):
        out, err = self.c.call("simulate", netlist="bad\nR1 a 0 1k\nX1 a b nosub\n.tran 1u 2u\n")
        self.assertTrue(err)
        self.assertTrue(any("NOSUB" in e.upper() for e in out["errors"]), out)
        slow = "slow\nV1 a 0 SIN(0 1 1MEG)\nR1 a 0 1k\n.tran 1n 100 0 1n\n.print tran v(a)\n"
        out, err = self.c.call("simulate", netlist=slow, timeout_s=1)
        self.assertTrue(err)
        self.assertIn("killed", out["error"])

    def test_no_timeout_by_default(self):
        info, _ = self.c.call("xyce_info")
        self.assertEqual((info["default_timeout_s"], info["max_timeout_s"]), (0, 0))
        out, err = self.c.call("simulate", netlist=RC, timeout_s=0)
        self.assertFalse(err, out)
        c = Client("--max-timeout", "1")
        try:
            slow = "slow\nV1 a 0 SIN(0 1 1MEG)\nR1 a 0 1k\n.tran 1n 100 0 1n\n.print tran v(a)\n"
            out, err = c.call("simulate", netlist=slow, timeout_s=0)
            self.assertIn("killed", out["error"])
        finally:
            c.close()

    def test_proxy_config(self):
        conf = os.path.join(self.dir, "proxy.json")
        with open(conf, "w") as f:
            f.write('{ // comment\n "upload_dir": "shared" }\n')
        self.put("a.cir", "a\nV1 a 0 1\nR1 a 0 1k\n.dc V1 0 1 1\n")
        c = Client("--proxy-config", conf)
        try:
            out, err = c.call("simulate_file", path="a.cir")
            self.assertFalse(err, out)
        finally:
            c.close()


if __name__ == "__main__":
    SERVER = os.path.abspath(sys.argv.pop(1))
    if not shutil.which("Xyce"):
        print("Xyce not installed: skipped")
        sys.exit(0)
    unittest.main()
