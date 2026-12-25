import concurrent.futures
import http.client
import json
import os
from pathlib import Path
import queue
import re
import secrets
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest

BINARY = Path(sys.argv.pop(1)).resolve(strict=True)
VERSION = "2025-06-18"
INIT = {"protocolVersion": VERSION, "capabilities": {},
        "clientInfo": {"name": "fixture", "version": "1"}}


def rpc(method, params=None, request_id=1):
    result = {"jsonrpc": "2.0", "method": method, "params": params or {}}
    if request_id is not None:
        result["id"] = request_id
    return result


def parallel(operation, values):
    with concurrent.futures.ThreadPoolExecutor(16) as pool:
        return list(pool.map(operation, values))


class Client:
    def __init__(self, port, token):
        self.port, self.token, self.session = port, token, None

    def send(self, body=None, *, method="POST", path="/mcp", headers=None, status=200):
        h = {"Content-Type": "application/json", "Accept": "application/json, text/event-stream",
             "Authorization": "Bearer " + self.token}
        if self.session:
            h.update({"Mcp-Session-Id": self.session, "MCP-Protocol-Version": VERSION})
        h.update(headers or {})
        c = http.client.HTTPConnection("127.0.0.1", self.port, timeout=45)
        try:
            data = json.dumps(body).encode() if isinstance(body, dict) else body
            c.request(method, path, body=data, headers=h)
            response = c.getresponse()
            content = response.read()
            if response.status != status:
                raise AssertionError((response.status, status, content[:240]))
            if response.getheader("Mcp-Session-Id"):
                self.session = response.getheader("Mcp-Session-Id")
            if status == 200:
                return json.loads(content)
            if status == 202 and content:
                raise AssertionError("Expected an empty notification response")
        finally:
            c.close()

    def start(self):
        result = self.send(rpc("initialize", INIT, "hello"))
        if result.get("id") != "hello" or not self.session:
            raise AssertionError(result)
        if result["result"]["protocolVersion"] != VERSION:
            raise AssertionError("Version negotiation failed")
        self.send(rpc("notifications/initialized", request_id=None), status=202)
        return self

    def call(self, name, **args):
        reply = self.send(rpc("tools/call", {"name": name, "arguments": args}))
        if "error" in reply or reply["result"].get("isError"):
            raise AssertionError(str(reply)[:360])
        return reply["result"]["content"][0]["text"]

    def index(self):
        return json.loads(self.call("index_repository", **{"async": False}))["project"]

    def targets(self):
        text = self.call("query_graph",
                         query="MATCH (a)-[:CALLS]->(b) WHERE a.name = 'start' RETURN b.name")
        return re.findall(r"target_([a-z]+)", text)

    def close(self):
        self.send(method="DELETE", status=204)


class SharedHttp(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory(prefix="cbm-http-", dir=Path.home() if os.name == "nt" else None)
        cls.addClassCleanup(cls.cleanup_dir, tmp)
        base = Path(tmp.name).resolve()
        cls.dirs = [base / name for name in ("base", "one", "two", "unrelated")]
        home = base / "home"
        home.mkdir(mode=0o700)
        cls.env = {key: value for key, value in os.environ.items()
                   if key.upper() in {"PATH", "SYSTEMROOT", "WINDIR", "COMSPEC", "PATHEXT",
                                     "SYSTEMDRIVE", "PROCESSOR_ARCHITECTURE", "USERNAME", "USERDOMAIN"}}
        for key in ("HOME", "USERPROFILE", "APPDATA", "LOCALAPPDATA", "TMP", "TEMP",
                    "XDG_CACHE_HOME", "XDG_CONFIG_HOME", "XDG_RUNTIME_DIR"):
            cls.env[key] = str(home)
        cls.env.update(CBM_CACHE_DIR=(base / "cache").as_posix(), GIT_CONFIG_NOSYSTEM="1",
                       GIT_CONFIG_GLOBAL=os.devnull, DO_NOT_TRACK="1", NO_COLOR="1")
        cls.tokens = [secrets.token_hex(32) for _ in range(7)]
        cls.env.update({f"CBM_TEST_KEY_{i}": t for i, t in enumerate(cls.tokens)})
        root = cls.dirs[0]
        root.mkdir()
        cls.dirs[3].mkdir()

        def git(*args):
            subprocess.run(["git", "-c", "user.name=Fixture", "-c", "user.email=test@example.invalid",
                            "-c", f"core.hooksPath={base / 'none'}", *args], check=True, cwd=root, env=cls.env)

        git("init", "-q", "-b", "test")
        cls.write(0, "base")
        git("add", "lib.rs")
        git("commit", "-qm", "fixture", "--no-gpg-sign")
        for i in (1, 2):
            git("worktree", "add", "-q", "-b", cls.dirs[i].name, str(cls.dirs[i]))
        for i in (1, 2, 3):
            cls.write(i, cls.dirs[i].name)
        cls.bindings = [f"--http-workspace=CBM_TEST_KEY_{i}={d}" for i, d in enumerate(cls.dirs)]
        cls.bindings.append(f"--http-readonly=CBM_TEST_KEY_4={root}")
        for i, name in enumerate(("named", "unindexed"), 5):
            path = base / name
            path.mkdir()
            (path / "lib.rs").write_text(f"fn target_{name}() {{}}\nfn start() {{ target_{name}(); }}\n")
            cls.bindings.append(f"--http-workspace=CBM_TEST_KEY_{i}={path}")
        cls.server, cls.port = cls.launch("--http-idle-seconds=0")
        cls.addClassCleanup(cls.stop, cls.server)

    @classmethod
    def cleanup_dir(cls, tmp):
        for _ in range(25):
            try:
                tmp.cleanup()
                return
            except PermissionError:
                time.sleep(.2)
        tmp.cleanup()

    @classmethod
    def write(cls, i, marker):
        (cls.dirs[i] / "lib.rs").write_text(
            f"pub fn target_{marker}() {{}}\npub fn start() {{ target_{marker}(); }}\n")

    @classmethod
    def launch(cls, *extra):
        p = subprocess.Popen([str(BINARY), "--mcp-http=0", *cls.bindings, *extra],
                             cwd=cls.dirs[0], env=cls.env, stdin=subprocess.PIPE,
                             stdout=subprocess.PIPE, text=True)
        ready = queue.Queue()
        threading.Thread(target=lambda: ready.put(p.stdout.readline()), daemon=True).start()
        try:
            match = re.fullmatch(r"http://127\.0\.0\.1:(\d+)/mcp\n", ready.get(timeout=12))
            if not match:
                raise AssertionError("No shared MCP endpoint")
            return p, int(match[1])
        except BaseException:
            cls.stop(p)
            raise

    @staticmethod
    def stop(p):
        if p.poll() is None:
            p.terminate()
            p.wait(timeout=12)
        p.stdout.close()
        p.stdin.close()

    def client(self, key=0):
        c = Client(self.port, self.tokens[key]).start()
        self.addCleanup(c.close)
        return c

    def test_transport(self):
        c = Client(self.port, self.tokens[0])
        init = rpc("initialize", INIT)
        c.send(init, headers={"Authorization": ""}, status=401)
        c.send(init, headers={"Authorization": "Bearer wrong"}, status=401)
        c.send(init, headers={"authorization": "Bearer duplicate"}, status=400)
        c.send(init, headers={"Host": "outside.invalid"}, status=403)
        c.send(init, headers={"Origin": "https://outside.invalid"}, status=403)
        c.send(init, path="/rpc", status=404)
        c.send(init, path="/mcp?project=other", status=404)
        c.send(init, headers={"Content-Type": "text/plain"}, status=415)
        c.send(b"[]", status=400)
        c.send(b'{"method":"initialize","jsonrpc":"2.0","method":"ping","id":1}', status=400)
        c.send(rpc("tools/list"), status=400)
        c.start()
        c.send(method="GET", status=405)
        c.send(rpc("ping"), headers={"MCP-Protocol-Version": "bad"}, status=400)
        c.send(rpc("ping"), headers={"Authorization": "Bearer " + self.tokens[1]}, status=404)
        c.send(rpc("ping"), headers={"Authorization": "Bearer " + self.tokens[4]}, status=404)
        self.assertEqual(c.send(rpc("resources/list"))["result"]["resources"], [])
        self.assertEqual(c.send(rpc("prompts/list"))["result"]["prompts"], [])
        self.assertEqual(c.send(rpc("unknown"))["error"]["code"], -32601)
        self.assertEqual(c.send(rpc("ping", request_id="x"))["id"], "x")
        c.close()
        c.send(rpc("ping"), status=404)

    def test_worktree_binding_and_concurrent_reindex(self):
        clients = [self.client(i % 4) for i in range(8)]
        names = parallel(lambda c: c.index(), clients)
        self.assertEqual(names[:4], names[4:])
        self.assertEqual(len(set(names)), 4)
        expected = [d.name for d in self.dirs]
        self.assertEqual(parallel(lambda c: c.targets(), clients * 3),
                         [[n] for n in expected] * 6)
        self.write(1, "edited")
        self.addCleanup(self.write, 1, "one")
        clients[5].index()
        expected[1] = "edited"
        self.assertEqual(parallel(lambda c: c.targets(), clients), [[n] for n in expected] * 2)

    def test_scoped_permissions_and_overrides(self):
        writer = self.client()
        name = writer.index()
        other = self.client(1).index()
        reader = self.client(4)
        self.assertEqual(reader.targets(), ["base"])
        def tools(c):
            return {t["name"]: t for t in c.send(rpc("tools/list"))["result"]["tools"]}
        view = tools(reader)
        self.assertIn("query_graph", view)
        self.assertNotIn("project", view["query_graph"]["inputSchema"].get("required", []))
        self.assertNotIn("index_repository", view)
        self.assertIn("index_repository", tools(writer))
        schema = tools(writer)["index_repository"]["inputSchema"]
        self.assertNotIn("repo_path", schema["properties"])
        self.assertNotIn("cross-repo-intelligence", schema["properties"]["mode"]["enum"])
        self.assertNotIn("list_projects", view)
        self.assertIn(name, reader.call("index_status"))
        for client, tool, args in [
            (reader, "index_repository", {}), (reader, "list_projects", {}),
            (writer, "delete_project", {"project": name}),
            (writer, "query_graph", {"project": other, "query": "MATCH (n) RETURN n"}),
            (writer, "query_graph", {"projectName": other}),
            (writer, "index_repository", {"mode": "cross-repo-intelligence"}),
            (writer, "index_repository", {"target_projects": ["*"]}),
            (writer, "index_repository", {"persistence": True}),
            (writer, "index_repository", {"name": other}),
            (writer, "index_repository", {"repo_path": str(self.dirs[1])}),
            (writer, "index_repository", {"repo_path": "../one"}),
        ]:
            with self.subTest(tool=tool, args=args):
                reply = client.send(rpc("tools/call", {"name": tool, "arguments": args}))
                self.assertIn("error", reply)
        self.assertEqual(reader.targets(), ["base"])

    def test_112_sessions_capacity_and_disconnect(self):
        clients = parallel(lambda _: Client(self.port, self.tokens[0]).start(), range(112))
        self.assertEqual(len({c.session for c in clients}), len(clients))
        Client(self.port, self.tokens[1]).send(rpc("initialize", INIT), status=503)
        if os.name == "nt":
            command = ("Get-CimInstance Win32_Process -Filter \"Name='codebase-memory-mcp.exe'\" "
                       "| Where-Object { $_.ExecutablePath -eq $env:CBM_TEST_BINARY "
                       "-and $_.CommandLine -notlike '*--index-worker*' } "
                       "| ForEach-Object { $_.ProcessId }")
            pids = subprocess.check_output(["powershell.exe", "-NoProfile", "-NonInteractive",
                                            "-Command", command], text=True, timeout=20,
                                           env=dict(os.environ, CBM_TEST_BINARY=str(BINARY)))
            self.assertEqual(len(pids.split()), 2, pids)
        clients[0].index()
        parallel(lambda c: c.send(rpc("notifications/cancelled", {"requestId": 1}, None),
                                  status=202), clients)
        self.assertEqual(parallel(lambda c: c.targets(), clients), [["base"]] * len(clients))
        parallel(lambda c: c.close(), clients[1:])
        self.assertEqual(clients[0].targets(), ["base"])
        self.assertEqual(self.client(1).send(rpc("ping"))["result"], {})
        clients[0].close()

    def test_async_index_visible_to_sibling_after_initiator_closes(self):
        sibling = self.client(2)
        c = Client(self.port, self.tokens[2]).start()
        try:
            job = json.loads(c.call("index_repository", **{"async": True}))
            self.assertTrue(job["async"])
            joined = json.loads(sibling.call("index_repository", **{"async": True}))
            self.assertEqual(joined["project"], job["project"])
        finally:
            c.close()
        deadline = time.monotonic() + 30
        while time.monotonic() < deadline:
            poll = json.loads(sibling.call("index_repository", status=True))
            self.assertEqual(poll["project"], job["project"])
            if poll["state"] in {"succeeded", "failed", "cancelled"}:
                break
            time.sleep(.1)
        self.assertEqual(poll["state"], "succeeded")
        self.assertEqual(sibling.targets(), ["two"])

    def test_active_cancellation_is_session_local(self):
        other = self.client()
        other.index()
        c = self.client(3)
        with tempfile.TemporaryDirectory(dir=self.dirs[3]) as folder:
            for n in range(256):
                Path(folder, f"fixture{n}.rs").write_text("".join(
                    f"fn worker_{n}_{i}() {{}}\n" for i in range(32)))
            with concurrent.futures.ThreadPoolExecutor(2) as pool:
                job = pool.submit(c.send, rpc("tools/call", {"name": "index_repository",
                                  "arguments": {"async": False}}, "shared-id"))
                cancel = rpc("notifications/cancelled", {"requestId": "shared-id"}, None)
                other.send(cancel, status=202)
                for _ in range(50):
                    if job.done():
                        break
                    time.sleep(.01)
                    c.send(cancel, status=202)
                response = job.result(timeout=10)
                self.assertEqual(response.get("error", {}).get("code"), -32800, str(response)[:160])
        self.assertEqual(other.targets(), ["base"])
        self.assertEqual(c.send(rpc("ping"))["result"], {})

    def test_credentials_and_roots_fail_closed(self):
        env = dict(self.env, WEAK_KEY="short", SAME_KEY=self.tokens[0],
                   CBM_ALLOWED_ROOT=str(self.dirs[0]))
        for args in [[], ["--http-workspace=MISSING=."], [self.bindings[0], self.bindings[0]],
                     [self.bindings[0], "--http-readonly=SAME_KEY=."], [self.bindings[1]],
                     ["--http-workspace=WEAK_KEY=."], [self.bindings[0], "--http-session-seconds=0"],
                     ["--http-workspace=CBM_TEST_KEY_0=missing-path"]]:
            with self.subTest(args=args):
                p = subprocess.run([str(BINARY), "--mcp-http=0", *args], cwd=self.dirs[0],
                                   env=env, capture_output=True, timeout=10)
                self.assertNotEqual(p.returncode, 0)
                self.assertNotIn(self.tokens[0].encode(), p.stderr + p.stdout)

    @unittest.skipUnless(os.environ.get("CBM_TEST_CODEX"), "Set CBM_TEST_CODEX to the Codex CLI")
    def test_codex_project_configs_and_independent_clients(self):
        with tempfile.TemporaryDirectory(dir=self.env["HOME"]) as home:
            trusted = "".join(f'[projects.{json.dumps(str(d))}]\ntrust_level = "trusted"\n'
                              for d in self.dirs[:3])
            Path(home, "config.toml").write_text('[analytics]\nenabled = false\n' + trusted)
            for i, path in enumerate(self.dirs[:3]):
                config = path / ".codex"
                config.mkdir()
                self.addCleanup(config.rmdir)
                self.addCleanup((config / "config.toml").unlink)
                (config / "config.toml").write_text(
                    f'[mcp_servers.cbm]\nurl = "http://127.0.0.1:{self.port}/mcp"\n'
                    f'bearer_token_env_var = "CBM_TEST_KEY_{i}"\nstartup_timeout_sec = 30\n')
            env = dict(self.env, CODEX_HOME=home, NO_PROXY="127.0.0.1,localhost",
                       HTTPS_PROXY="http://127.0.0.1:1", HTTP_PROXY="http://127.0.0.1:1")
            p = subprocess.Popen([os.environ["CBM_TEST_CODEX"], "app-server", "--listen", "stdio://"],
                                 cwd=self.dirs[0], env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                 stderr=subprocess.DEVNULL, text=True, encoding="utf-8")
            replies, lock = {}, threading.Lock()

            def receive():
                for line in p.stdout:
                    msg = json.loads(line)
                    if "method" not in msg and msg.get("id") in replies:
                        replies[msg["id"]].put(msg)

            def request(method, **params):
                with lock:
                    key = len(replies) + 1
                    replies[key] = queue.Queue()
                    body = rpc(method, params, None if method == "initialized" else key)
                    p.stdin.write(json.dumps(body) + "\n")
                    p.stdin.flush()
                if "id" in body:
                    reply = replies[key].get(timeout=45)
                    self.assertNotIn("error", reply)
                    return reply["result"]

            def query(thread_id):
                result = request("mcpServer/tool/call", threadId=thread_id, server="cbm",
                                 tool="query_graph", arguments={
                                     "query": "MATCH (a)-[:CALLS]->(b) WHERE a.name = 'start' RETURN b.name"})
                self.assertFalse(result.get("isError"), str(result)[:200])
                return re.findall(r"target_([a-z]+)", result["content"][0]["text"])

            receiver = threading.Thread(target=receive, daemon=True)
            receiver.start()
            try:
                request("initialize", clientInfo={"name": "cbm_test", "version": "1.0.0"},
                        capabilities={"experimentalApi": True})
                request("initialized")
                clients = [self.client(i) for i in range(3)]
                parallel(lambda c: c.index(), clients)
                ids = [request("thread/start", ephemeral=True, cwd=str(self.dirs[i % 3]),
                               approvalPolicy="never", sandbox="read-only")["thread"]["id"]
                       for i in range(24)]
                self.assertEqual(len(set(ids)), len(ids))
                expected = [["base"], ["one"], ["two"]]
                self.assertEqual(parallel(query, ids), expected * 8)
                self.addCleanup(self.write, 1, "one")
                self.write(1, "changed")
                clients[1].index()
                expected[1] = ["changed"]
                self.assertEqual(parallel(query, ids), expected * 8)
                self.assertEqual(parallel(lambda c: c.targets(), clients), expected)
            finally:
                p.stdin.close()
                try:
                    p.wait(timeout=12)
                except subprocess.TimeoutExpired:
                    p.kill()
                    p.wait()
                receiver.join(timeout=3)
                p.stdout.close()

    def test_one_session_concurrent_calls_and_malformed_messages(self):
        c = self.client()
        c.index()
        self.assertEqual(parallel(lambda _: c.targets(), range(8)), [["base"]] * 8)
        c.send(b'{"jsonrpc":"2.0","id":9,"method":"tools/call","params":{"name":"search_graph",'
               b'"arguments":{"project":"bad","project":"another"}}}', status=400)
        c.send(b'{"jsonrpc":"2.0","id":0,"method":"ping"}\x00ignored', status=400)
        c.send(rpc("ping"), headers={"mcp-session-id": "another"}, status=400)
        self.assertEqual(c.targets(), ["base"])

    def stdio(self, args):
        messages = [rpc("initialize", INIT), rpc("notifications/initialized", request_id=None),
                    rpc("tools/call", args, 2)]
        p = subprocess.run([str(BINARY)], cwd=self.dirs[0], env=self.env,
                           input="".join(json.dumps(m) + "\n" for m in messages), text=True,
                           capture_output=True, check=True, timeout=35)
        return p.stdout

    def test_existing_named_index_and_unrelated_shadow(self):
        base = self.client().index()
        self.assertTrue(base.endswith("base"))
        root = self.dirs[0].parent
        for path, name in [("named", "custom"), ("shadow", "foreign-" + base[:-4] + "unindexed")]:
            if path == "shadow":
                (root / path).mkdir()
                (root / path / "lib.rs").write_text("fn target_wrong() {}\nfn start() { target_wrong(); }\n")
            output = self.stdio({"name": "index_repository", "arguments": {
                "repo_path": str(root / path), "name": name, "async": False}})
            self.assertIn(name, output)
        unindexed = self.client(6)
        response = unindexed.send(rpc("tools/call", {"name": "query_graph", "arguments": {
            "query": "MATCH (a)-[:CALLS]->(b) WHERE a.name = 'start' RETURN b.name"}}))
        self.assertTrue(response.get("result", {}).get("isError") or "error" in response, str(response)[:240])
        self.assertNotIn("target_wrong", str(response))
        self.assertNotIn("foreign-", str(response))
        named = self.client(5)
        self.assertEqual(named.targets(), ["named"])
        self.assertEqual(named.index(), "custom")
        self.assertEqual(named.targets(), ["named"])

    def test_stdio_shares_the_index_without_http_credentials(self):
        project = self.client().index()
        args = {"name": "query_graph", "arguments": {
            "project": project, "query": "MATCH (a)-[:CALLS]->(b) WHERE a.name = 'start' RETURN b.name"}}
        self.assertIn("target_base", self.stdio(args))

    @unittest.skipUnless(os.name == "nt", "Windows login and harness startup")
    def test_startup_helper_reuses_the_listener(self):
        script = Path(__file__).resolve().parents[1] / "scripts" / "start-shared-mcp.ps1"
        root = self.dirs[0].parent / "path with spaces"
        root.mkdir()
        with socket.socket() as sock:
            sock.bind(("127.0.0.1", 0))
            port = sock.getsockname()[1]
        cmd = ["powershell.exe", "-NoProfile", "-NonInteractive", "-File", str(script),
               "-Binary", str(BINARY), "-Port", str(port), "-IdleSeconds", "6",
               "-SessionSeconds", "10", "-Workspace", f"CBM_TEST_KEY_0={root}"]
        def start(command):
            return subprocess.run(command, env=self.env, capture_output=True,
                                  cwd=self.dirs[0], text=True, timeout=25)
        p = start(cmd)
        self.assertEqual(p.returncode, 0, p.stderr[:320])
        self.assertIn(f"http://127.0.0.1:{port}/mcp", p.stdout)
        c = Client(port, self.tokens[0]).start()
        try:
            p = start(cmd)
            self.assertEqual(p.returncode, 0, p.stderr[:320])
            self.assertEqual(c.send(rpc("ping"))["result"], {})
            conflict = start(cmd[:-1] + [f"CBM_TEST_KEY_0={self.dirs[1]}"])
            self.assertNotEqual(conflict.returncode, 0)
            self.assertNotIn(self.tokens[0], conflict.stdout + conflict.stderr)
        finally:
            c.close()
        until = time.monotonic() + 15
        while time.monotonic() < until:
            with socket.socket() as sock:
                if sock.connect_ex(("127.0.0.1", port)) != 0:
                    return
            time.sleep(.4)
        self.fail("Idle listener did not shut down")

    def test_session_expiry_and_idle_shutdown(self):
        p, port = self.launch("--http-idle-seconds=2", "--http-session-seconds=1")
        self.addCleanup(self.stop, p)
        client = Client(port, self.tokens[0]).start()
        time.sleep(1.4)
        client.send(rpc("ping"), status=404)
        self.assertEqual(p.wait(timeout=8), 0)
        self.assertEqual(self.server.poll(), None)


if __name__ == "__main__":
    unittest.main(verbosity=2)
