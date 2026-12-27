"""Private, temporary Pebble CA. No public ACME directory or external DNS."""
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
from http.client import HTTPSConnection
import json
import os
from pathlib import Path
import socket
import ssl
import subprocess
import time


def stop(proc):
    if proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()


def run(root, cli, tools, directory, nodes, message, reuse):
    with ExitStack() as stack:
        # Keep every selected port distinct until the services are about to launch.
        ports = []
        for _ in range(4):
            sock = stack.enter_context(socket.socket())
            sock.bind(("127.0.0.1", 0))
            ports.append(f"127.0.0.1:{sock.getsockname()[1]}")
    dns, control, api, management = ports
    gate, client = directory / "gate", directory / "client"
    subprocess.run([cli, "build", root / "src/gate.lsyn", gate], check=True)
    subprocess.run(["go", "build", "-o", client, "."], cwd=root / "acme", check=True)
    subprocess.run(["openssl", "req", "-x509", "-newkey", "ec",
                    "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes", "-days", "1",
                    "-subj", "/CN=pebble-local", "-addext", "subjectAltName=IP:127.0.0.1",
                    "-keyout", "api.key", "-out", "api.pem"], cwd=directory,
                   check=True, capture_output=True, timeout=15)
    config = {"listenAddress": api, "managementListenAddress": management,
              "certificate": "api.pem", "privateKey": "api.key",
              "httpPort": int(nodes[0].address.split(":")[1]), "tlsPort": 5001,
              "profiles": {"default": {"description": "local", "validityPeriod": 86400}}}
    (directory / "pebble.json").write_text(json.dumps({"pebble": config}))
    env = {k: v for k, v in os.environ.items()
           if not k.startswith("PEBBLE_") and not k.lower().endswith("_proxy")}
    env.update(PEBBLE_VA_NOSLEEP="1", PEBBLE_WFE_NONCEREJECT="0",
               PEBBLE_AUTHZREUSE="100", EDGE_TEST_FRESH="0" if reuse else "1")
    with ExitStack() as stack:
        log = stack.enter_context((directory / "pebble.log").open("w+"))

        def launch(command, **kw):
            p = subprocess.Popen(command, cwd=directory, env=env, stderr=log, **kw)
            stack.callback(stop, p)
            return p

        resolver = launch([tools / "pebble-challtestsrv", "-dnsserver", dns, "-management", control,
                           "-http01=", "-https01=", "-tlsalpn01=", "-doh=", "-defaultIPv6="], stdout=log)
        ca = launch([tools / "pebble", "-config", "pebble.json", "-dnsserver", dns], stdout=log)
        trust = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        trust.load_verify_locations(cafile=str(directory / "api.pem"))
        for _ in range(100):
            if ca.poll() is not None or resolver.poll() is not None:
                raise RuntimeError((directory / "pebble.log").read_text()[-1000:])
            conn = HTTPSConnection(management, context=trust, timeout=3)
            try:
                conn.request("GET", "/roots/0")
                res = conn.getresponse()
                assert res.status == 200
                (directory / "issuer.pem").write_bytes(res.read())
                break
            except ConnectionRefusedError:
                time.sleep(0.05)
            finally:
                conn.close()
        else:
            raise TimeoutError("Pebble did not start")
        https = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        https.load_verify_locations(cafile=str(directory / "issuer.pem"))
        schedule = directory / "schedule"
        subprocess.run([cli, "build", root / "src/schedule.lsyn", schedule], check=True)
        members = [n.address for n in nodes]
        command = [client, api, "api.pem", "issuer.pem", gate, *members]
        journal = directory / "order.json"

        def state():
            return json.loads(journal.read_text()) if journal.exists() else None

        def decide(now, installed):
            tick = {"host": "alpha.test", "now": now, "state": state(), "installed": installed}
            result = subprocess.run([schedule, *members], input=json.dumps(tick) + "\n", text=True,
                                    capture_output=True, check=True, timeout=10)
            return json.loads(result.stdout)

        # Bootstrap only the public CA root. The coordinator has a separate identity.
        for node in nodes:
            (node.path / "issuer.pem").write_bytes((directory / "issuer.pem").read_bytes())
        anonymous = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        anonymous.load_verify_locations(cafile=str(nodes[0].path / "node.pem"))
        for context in (anonymous, nodes[1].context):
            try:
                nodes[0].send({}, context)
            except ssl.SSLError:
                pass
            else:
                raise AssertionError("unexpected control identity accepted")

        def start():
            return launch(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)

        issuer = start()

        def crash():
            nonlocal issuer
            issuer.kill()
            issuer.wait(timeout=5)
            issuer.stdin.close()
            issuer.stdout.close()
            issuer = start()

        def ask(action):
            issuer.stdin.write(action + "\n")
            issuer.stdin.flush()
            try:
                return message(issuer)
            except AssertionError as exc:
                raise RuntimeError((directory / "pebble.log").read_text()[-1600:]) from exc

        def send(node, payload):
            return node.send(dict(payload, node=node.name), endpoint="/challenge")

        def retire(node, payload):
            assert send(node, payload) == 201
            assert send(node, payload) == 204

        last_removal = None
        previous = None
        now = int(time.time())
        installed = []
        for version in (1, 2):
            decision = decide(now, installed)
            assert decision == {"action": "order", "generation": version, "targets": []}, decision
            line = ask(f"ensure {decision['generation']}")
            installed = []
            fresh = version == 1 or not reuse
            if fresh:
                assert line.startswith("{"), line
                proof = json.loads(line)
                assert proof.pop("host") == "alpha.test"
                path = "/.well-known/acme-challenge/" + proof["token"]
                update = dict(proof, host="alpha.test", owner="alice", generation=version,
                              expires=int(time.time()) + 300)
                removal = dict(host="alpha.test", owner="alice", generation=version,
                               token=proof["token"], retire=True)
                assert send(nodes[0], dict(update, host="beta.test", owner="bob")) == 403
                assert send(nodes[0], dict(update, owner="bob")) == 403
                assert send(nodes[0], dict(update, typo=1)) == 400
                assert send(nodes[0], dict(update, Owner="alice")) == 400
                assert send(nodes[0], dict(update, expires=1)) == 422
                assert send(nodes[0], dict(update, answer="mismatched.value")) == 422
                with ExitStack() as cleanup:
                    for node in nodes[:-1]:
                        assert send(node, update) == 201
                        cleanup.callback(retire, node, removal)
                        assert send(node, update) == 204
                        if last_removal:
                            assert send(node, last_removal) == 409
                        assert send(node, dict(removal, token="wrong")) == 409
                        node.reload()
                        assert node.request("alpha.test", path) == (200, proof["answer"])
                        assert node.request("beta.test", path)[0] == 404
                    assert ask("probe") == "pending"
                    assert not (directory / f"chain{version}.pem").exists()
                    if version == 1:
                        contender = subprocess.run(command, cwd=directory, env=env, input="", text=True,
                                                   capture_output=True, timeout=5)
                        assert contender.returncode and "coordinator lock" in contender.stderr
                        pending = state()
                        crash()
                        decision = decide(now, [])
                        assert decision == {"action": "resume", "generation": 1, "targets": []}
                        assert json.loads(ask("ensure 1")) == dict(proof, host="alpha.test")
                        assert state() == pending
                    assert send(nodes[-1], update) == 201
                    cleanup.callback(retire, nodes[-1], removal)
                    line = ask("probe")
                last_removal = removal
                for node in nodes:
                    assert send(node, update) == 409
                    assert node.request("alpha.test", path)[0] == 404
                    assert "proof" not in json.loads((node.path / "sites.json").read_text())[0]
            assert line == "finalized", line
            pending = state()
            if version == 1:
                crash()
                assert decide(now, [])["action"] == "resume"
                line = ask("ensure 1")
            else:
                line = ask("store")
            assert line == f"issued {version} reused={str(not fresh).lower()}", line
            current = state()
            assert current["order"] == pending["order"] and current["phase"] == "issued"
            assert current["generation"] == version
            assert ask(f"ensure {version}") == f"stored {version}"
            now = int(time.time())
            chain = directory / f"chain{version}.pem"
            key = directory / f"key{version}.pem"
            leaf = ssl.PEM_cert_to_DER_cert(chain.read_text().split("-----END CERTIFICATE-----")[0]
                                           + "-----END CERTIFICATE-----")
            assert previous != leaf
            for node in nodes:
                decision = decide(now, installed)
                assert decision["action"] == "deploy" and decision["generation"] == version
                assert sorted(set(members) - set(installed)) == decision["targets"]
                if previous:
                    assert node.https(https, previous)[0] == 200
                payload = dict(node=node.name, host="alpha.test", generation=version,
                               chain=chain.read_text(), key=key.read_text())
                assert node.send(dict(payload, node="unknown")) == 403
                assert node.send(dict(payload, host="beta.test")) == 403
                assert node.send(dict(payload, key="invalid")) == 422
                if previous:
                    # Matching pair for another identity.
                    assert node.send(dict(payload, chain=(directory / "api.pem").read_text(),
                                          key=(directory / "api.key").read_text())) == 422
                    assert node.https(https, previous)[0] == 200
                # Concurrent duplicate deliveries and a site reload must converge.
                with ThreadPoolExecutor(max_workers=3) as pool:
                    calls = [pool.submit(node.send, payload) for _ in range(3)]
                    node.reload()
                    assert sorted(call.result() for call in calls) == [201, 204, 204]
                assert node.send(payload) == 204
                assert node.send(dict(payload, chain="conflict")) == 409
                assert node.send(dict(payload, generation=version - 1)) == 409
                assert node.https(https, leaf)[0] == 200
                assert (node.path / "delivery.json").stat().st_mode & 0o077 == 0
                assert not list(node.path.glob(".delivery-*"))
                installed.append(node.address)
                if len(installed) == 1:
                    crash()
                    assert ask(f"ensure {version}") == f"stored {version}"
            previous = leaf
            assert decide(now, installed)["action"] == "wait"
            if version == 1:
                # The local profile lasts a day. Advance only the Syntrel policy clock.
                now = current["not_after"] - (current["not_after"] - current["not_before"]) // 2
                assert decide(now - 1, installed)["action"] == "wait"
        # Full gateway restart must retain both the key pair and its generation.
        for node in nodes:
            node.close()
            node.start()
            assert node.https(https, previous)[0] == 200
            assert node.send(dict(payload, node=node.name)) == 204
            assert node.send(dict(payload, node=node.name, generation=1)) == 409
            assert send(node, update) == 409
            assert node.request("alpha.test", path)[0] == 404
        issuer.stdin.close()
        assert issuer.wait(timeout=5) == 0
        issuer.stdout.close()
        trace = (directory / "pebble.log").read_text()
        assert trace.count("POST /order-plz") == 2, "unexpected newOrder requests"
        assert trace.count("POST /finalize-order/") == 2, "unexpected finalization requests"
        assert trace.count("Issued certificate serial") == 2, "expected exactly two certificates"
        print(len(nodes), "nodes passed Pebble HTTP-01, mTLS delivery, restart and two orders, reuse =", reuse)
