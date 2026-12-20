import re, io, os, sys

base = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
html_path = base + "/web/index.html"
cpp_path = base + "/ps4/src/server.cpp"

html = io.open(html_path, encoding="utf-8").read()
src = io.open(cpp_path, encoding="utf-8").read()

pat = re.compile(r'(static const char \*WEB_PAGE = R"HTML\()[\s\S]*?(\)HTML";)')
m = pat.search(src)
if not m:
    print("WEB_PAGE block not found")
    sys.exit(1)

src2 = pat.sub(lambda mm: mm.group(1) + html + mm.group(2), src)
io.open(cpp_path, "w", encoding="utf-8").write(src2)
print("embedded bytes:", len(html))
