// Kairn website: a tiny static file server for buzzcloud.win/kairn/.
// Runs as the systemd user unit `kairn-site` (port 4390); a reverse proxy serves it at buzzcloud.win/kairn/ with the
// prefix stripped (Caddyfile.snippet), so pages must use relative URLs.
// Serves only files inside ./public, GET/HEAD only. No dependencies.
const http = require("http");
const fs = require("fs");
const path = require("path");

const PORT = Number(process.env.PORT || 4390);
const ROOT = path.join(__dirname, "public");
const TYPES = {
  ".html": "text/html; charset=utf-8", ".css": "text/css; charset=utf-8", ".js": "text/javascript; charset=utf-8",
  ".svg": "image/svg+xml", ".png": "image/png", ".jpg": "image/jpeg", ".webp": "image/webp", ".ico": "image/x-icon",
  ".json": "application/json", ".txt": "text/plain; charset=utf-8", ".woff2": "font/woff2", ".xml": "application/xml",
};

http.createServer((req, res) => {
  if (req.method !== "GET" && req.method !== "HEAD") { res.writeHead(405, { Allow: "GET, HEAD" }); return res.end(); }
  let url;
  try { url = decodeURIComponent(new URL(req.url, "http://x").pathname); } catch { res.writeHead(400); return res.end(); }
  if (url === "/healthz") { res.writeHead(200, { "Content-Type": "text/plain" }); return res.end("ok"); }
  let file = path.normalize(path.join(ROOT, url));
  if (!file.startsWith(ROOT)) { res.writeHead(403); return res.end(); }
  fs.stat(file, (err, st) => {
    if (!err && st.isDirectory()) file = path.join(file, "index.html");
    fs.readFile(file, (err2, data) => {
      if (err2) {
        // Unknown paths get the page itself (docs use #/ routes, so this only catches typos).
        return fs.readFile(path.join(ROOT, "index.html"), (e3, page) => {
          res.writeHead(e3 ? 404 : 404, { "Content-Type": "text/html; charset=utf-8" });
          res.end(req.method === "HEAD" || e3 ? undefined : page);
        });
      }
      const ext = path.extname(file).toLowerCase();
      res.writeHead(200, {
        "Content-Type": TYPES[ext] || "application/octet-stream",
        "Cache-Control": ext === ".html" ? "no-cache" : "public, max-age=86400",
        "X-Content-Type-Options": "nosniff",
        "Referrer-Policy": "strict-origin-when-cross-origin",
      });
      res.end(req.method === "HEAD" ? undefined : data);
    });
  });
}).listen(PORT, "0.0.0.0", () => console.log(`kairn-site on :${PORT}`));
