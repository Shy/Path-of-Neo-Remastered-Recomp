# Draws the launcher's art (game/src/launcher/make_art.html in headless Chrome) into game/src/launcher/art/*.jpg.
# Original drawings from the launcher design's scene code; no game images. Run: python -I scripts/make_launcher_art.py
import base64, os, subprocess, sys
root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
page = os.path.join(root, 'game', 'src', 'launcher', 'make_art.html')
art = os.path.join(root, 'game', 'src', 'launcher', 'art')
chrome = r'C:\Program Files\Google\Chrome\Application\chrome.exe'
prof = os.path.join(os.environ.get('TEMP', '.'), 'pon_art_chrome')
dom = subprocess.run([chrome, '--headless=new', '--disable-gpu', '--user-data-dir=' + prof, '--virtual-time-budget=60000',
                      '--dump-dom', 'file:///' + page.replace('\\', '/')], capture_output=True, text=True, encoding='utf-8', errors='replace', timeout=300).stdout
os.makedirs(art, exist_ok=True)
n = 0
for line in dom.split('\n'):
    line = line.strip()
    if '<pre id="out">' in line: line = line.split('<pre id="out">', 1)[1]
    if ' data:image/jpeg;base64,' not in line: continue
    name, url = line.split(' ', 1)
    data = base64.b64decode(url.split(',', 1)[1].split('<')[0])
    open(os.path.join(art, name + '.jpg'), 'wb').write(data)
    n += 1
    print(name, len(data))
print(n, 'pictures')
sys.exit(0 if n else 1)
