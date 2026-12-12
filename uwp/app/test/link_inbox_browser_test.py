"""Send the same synthetic file and folder through real mobile Chromium form navigation."""
from playwright.sync_api import sync_playwright
import subprocess
import shutil
import sys
with sync_playwright() as pw:
    b=pw.chromium.launch(headless=True,executable_path=shutil.which("google-chrome"))
    p=b.new_page(viewport={'width':390,'height':844},is_mobile=True,device_scale_factor=1,has_touch=True)
    proc=subprocess.Popen([sys.argv[1], sys.argv[2]],stdout=subprocess.PIPE,text=True)
    try:
        addr=proc.stdout.readline().split()[0]
        p.on("requestfailed", lambda request: print("Browser request failed",request.method,request.failure))
        p.goto(addr,wait_until="load",timeout=16000)
        assert p.get_by_role('button',name='Send to Xbox').is_visible()
        for width in [320, 375,390,420, 820]:
            p.set_viewport_size({"width":width,"height":700})
            assert p.evaluate("document.documentElement.scrollWidth===window.innerWidth")
        p.get_by_role("textbox").fill("https://example.org/disc%20one.zip?part=1&abc=AZ%2b+6")
        p.get_by_role("button",name="Send to Xbox").tap()
        p.get_by_role("heading",name='Link sent').wait_for(timeout=16000)
        second=proc.stdout.readline().strip()
        p.goto(second,timeout=16000)
        p.get_by_role("textbox").fill("192.168.1.5:8123/1234")
        p.get_by_role("button",name="Browse a shared folder").tap()
        p.get_by_role("heading",name='Link sent').wait_for(timeout=16000)
        assert proc.wait(timeout=4)==0
        print("Mobile Chromium, 5 viewport widths, file and library forms passed.")
    finally:
        if proc.poll() is None: proc.kill()
        b.close()
