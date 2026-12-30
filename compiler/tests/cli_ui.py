"""Offline transcript rendering, public UI boundaries and backend parity."""
import base64
import hashlib
from html.parser import HTMLParser
import json
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
example = Path(__file__).resolve().parents[2] / "examples/ui/transcript.lsyn"


class Page(HTMLParser):
    def __init__(self):
        super().__init__()
        self.current = None
        self.tags = []
        self.text = []
        self.policy = ""
        self.script = ""

    def handle_starttag(self, tag, attrs):
        self.current = tag
        self.tags.append(tag)
        attrs = dict(attrs)
        assert not any(key.startswith("on") or key in ("src", "href", "action") for key in attrs)
        if tag == "meta" and "http-equiv" in attrs:
            self.policy = attrs["content"]

    def handle_endtag(self, tag):
        self.current = None

    def handle_data(self, data):
        if self.current == "script":
            self.script += data
        elif self.current != "style":
            self.text.append(data)


def run(*cmd, data=b"", status=0):
    p = subprocess.run(cmd, input=data, capture_output=True, cwd=work, timeout=30)
    assert p.returncode == status, (cmd, p.returncode, p.stderr[:500])
    return p


def check_page(document, cards):
    page = Page()
    page.feed(document.decode())
    page.close()
    assert page.tags.count("article") == cards
    assert page.tags.count("script") == 1 and page.tags.count("style") == 1
    assert "default-src 'none'" in page.policy and "form-action 'none'" in page.policy
    digest = base64.b64encode(hashlib.sha256(page.script.encode()).digest()).decode()
    assert f"script-src 'sha256-{digest}'" in page.policy
    return page


with tempfile.TemporaryDirectory() as work:
    app = Path(work) / "viewer"
    run(cli, "build", "-O2", example, app)
    commands = [(cli, "start", example), (cli, "start-jit", example), (app,)]
    attack = """</title><script>unexpected()</script><img src=x onerror="unexpected()"> &amp; '🌱'"""
    message = {"role": attack, "text": "é<&>\n" + attack, "detail": attack}
    row = json.dumps(message, ensure_ascii=False).encode() + b"\n"
    outputs = [run(*cmd, data=row).stdout for cmd in commands]
    assert len(set(outputs)) == 1
    page = check_page(outputs[0], 1)
    assert "img" not in page.tags and page.text.count(attack) == 2 and message["text"] in page.text
    assert "details" in page.tags and "summary" in page.tags
    assert b"<p>" in run(app).stdout
    for cmd in commands:
        error = run(*cmd, data=row + b"{}\n", status=1)
        assert not error.stdout and b"2" in error.stderr
    source = Path(work) / "main.lsyn"
    source.write_text('''from std import ui
stdout.write_line(ui.window("</title><img>", ui.disclosure("<b>", ui.text("&lt;"))))?
''')
    page = check_page(run(cli, "start", source).stdout, 0)
    assert "img" not in page.tags and "b" not in page.tags
    assert "</title><img>" in page.text and "<b>" in page.text and "&lt;" in page.text
    for value in ('ui.View("<b>")', 'ui.View.try_create(markup = "<b>")', 'ui.text("safe").markup'):
        source.write_text(f"from std import ui\nval node = {value}\n")
        assert b"E_VISIBILITY" in run(cli, "check", source, status=1).stderr
