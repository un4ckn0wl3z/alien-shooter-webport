# Builds the Thai translation overlay (lang/th) in TIS-620 / cp874, the single-byte encoding the engine passes
# through unchanged. The translations live in th_texts.py (UTF-8; kept out of git because they are
# derived from the game's text). Edit them and re-run:  python lang/make_th.py
import os, sys
HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, 'th')

# Text/*.txt translations are loaded from th_text/*.txt (UTF-8), one file per original name.
def write_cp874(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    data = text.replace('\r\n', '\n').replace('\n', '\r\n').encode('cp874')
    open(path, 'wb').write(data)

def main():
    sys.path.insert(0, HERE)
    from th_texts import STRINGS_INI, TEXTS
    write_cp874(os.path.join(OUT, 'strings.ini'), STRINGS_INI)
    n = 0
    for name, text in TEXTS.items():
        write_cp874(os.path.join(OUT, 'Text', name), text)
        n += 1
    src = os.path.join(HERE, 'th_text')
    if os.path.isdir(src):
        for name in sorted(os.listdir(src)):
            if name.lower().endswith('.txt'):
                write_cp874(os.path.join(OUT, 'Text', name), open(os.path.join(src, name), encoding='utf-8').read())
                n += 1
    print('wrote strings.ini and %d text files to %s' % (n, OUT))

if __name__ == '__main__':
    main()
