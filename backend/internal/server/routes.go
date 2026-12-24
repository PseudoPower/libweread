package server

import (
	"encoding/json"
	"fmt"
	"io/fs"
	"net"
	"net/http"
	"path"
	"strconv"
	"strings"
	"time"
)

type imageData []byte

func reply(w http.ResponseWriter, data any, err error) {
	if image, ok := data.(imageData); ok && err == nil {
		mime := http.DetectContentType(image)
		if mime == "image/png" || mime == "image/jpeg" {
			w.Header().Set("Content-Type", mime)
			_, _ = w.Write(image)
			return
		}
		err = problem("IMAGE_NOT_FOUND", "图片不可用")
	}
	w.Header().Set("Content-Type", "application/json; charset=utf-8")
	code := 200
	if err != nil {
		f := failureOf(err)
		switch f.Name {
		case "WR_ERR_NOT_LOGGED_IN", "WR_ERR_AUTH_EXPIRED":
			code = 401
		case "WR_ERR_NEED_PAY":
			code = 402
		case "WR_ERR_CAPTCHA_REQUIRED":
			code = 403
		case "CACHE_MISS", "BOOK_NOT_FOUND", "CHAPTER_NOT_FOUND", "IMAGE_NOT_FOUND":
			code = 404
		case "NETWORK_OFF", "CACHE_CORRUPT", "BUSY", "SIGNED_IN", "OFFLINE", "WR_ERR_BOOK_VERSION":
			code = 409
		case "WR_ERR_HTTP", "WR_ERR_SERVER", "WR_ERR_JSON", "WR_ERR_ARCHIVE", "WR_ERR_CRYPTO":
			code = 502
		case "INTERNAL", "WR_ERR_STORAGE", "WR_ERR_NOMEM":
			code = 500
		default:
			code = 400
		}
		data = map[string]any{"error": f}
	}
	w.WriteHeader(code)
	_ = json.NewEncoder(w).Encode(data)
}

func (s *Server) events(w http.ResponseWriter, r *http.Request) {
	flusher, ok := w.(http.Flusher)
	if !ok {
		http.Error(w, "stream unavailable", 500)
		return
	}
	w.Header().Set("Content-Type", "text/event-stream")
	tick := time.NewTicker(15 * time.Second)
	defer tick.Stop()
	for {
		s.mu.Lock()
		changed, rev := s.changed, s.revision
		payload, _ := json.Marshal(s.state)
		s.mu.Unlock()
		if _, err := fmt.Fprintf(w, "id: %d\ndata: %s\n\n", rev, payload); err != nil {
			return
		}
		flusher.Flush()
		select {
		case <-r.Context().Done():
			return
		case <-tick.C:
		case <-changed:
		}
	}
}

func (s *Server) Routes(assets fs.FS) http.Handler {
	m := http.NewServeMux()
	s.epubRoutes(m)
	s.offlineRoutes(m)
	for _, path := range []string{"/api/status", "/api/auth/status"} {
		m.HandleFunc("GET "+path, func(w http.ResponseWriter, r *http.Request) { reply(w, s.snapshot(), nil) })
	}
	m.HandleFunc("POST /api/auth/start", func(w http.ResponseWriter, r *http.Request) {
		err := s.startLogin()
		reply(w, s.snapshot(), err)
	})
	m.HandleFunc("POST /api/auth/cancel", func(w http.ResponseWriter, r *http.Request) {
		s.stopLogin()
		reply(w, s.snapshot(), nil)
	})
	m.HandleFunc("GET /api/auth/qr", func(w http.ResponseWriter, r *http.Request) {
		s.mu.Lock()
		data := s.qr
		s.mu.Unlock()
		kind := http.DetectContentType(data)
		if kind != "image/png" && kind != "image/jpeg" {
			http.NotFound(w, r)
			return
		}
		w.Header().Set("Content-Type", kind)
		_, _ = w.Write(data)
	})
	m.HandleFunc("POST /api/auth/logout", s.serial(func(r *http.Request) (any, error) {
		s.client.Logout()
		s.resetCache()
		return map[string]bool{"ok": true}, nil
	}))
	m.HandleFunc("POST /api/auth/demo", s.serial(func(r *http.Request) (any, error) {
		st := s.snapshot()
		if st.LoggedIn && st.Mode == "live" {
			return nil, problem("SIGNED_IN", "请先退出当前账号")
		}
		if err := s.switchClient(true); err != nil {
			return nil, err
		}
		return s.snapshot(), nil
	}))
	m.HandleFunc("GET /api/shelf", s.serial(func(r *http.Request) (any, error) {
		q := r.URL.Query()
		full := q.Get("mode") == "full"
		return s.loadShelf(full, q.Get("refresh") == "1" || q.Has("mode") && s.shelf != nil && full != s.shelf.Full)
	}))
	m.HandleFunc("GET /api/images/{key}", s.serial(func(r *http.Request) (any, error) {
		key := r.PathValue("key")
		if len(key) != 32 || strings.Trim(key, "0123456789abcdef") != "" {
			return nil, problem("INVALID_ID", "无效的图片 ID")
		}
		data, err := s.client.Image(key)
		if err != nil {
			return nil, problem("IMAGE_NOT_FOUND", "图片不可用")
		}
		return imageData(data), nil
	}))
	m.HandleFunc("GET /api/books/{id}/cover", s.serial(func(r *http.Request) (any, error) {
		b, err := s.findBook(r.PathValue("id"))
		if err != nil {
			return nil, err
		}
		if b.Local && b.HasCover {
			if p, e := s.localIndex(*b); e == nil && p.Cover != "" {
				if data, e := s.client.EPUBBytes(*b, p.Cover); e == nil {
					return imageData(data), nil
				}
			}
		}
		if !b.HasCover || b.Cover == "" {
			return nil, problem("IMAGE_NOT_FOUND", "无封面")
		}
		start := time.Now()
		data, err := s.client.Cover(*b)
		s.operation("wr_book_cover", start, err)
		if err != nil {
			return nil, problem("IMAGE_NOT_FOUND", "封面不可用")
		}
		return imageData(data), nil
	}))
	m.HandleFunc("GET /api/books/{id}/chapters", s.serial(func(r *http.Request) (any, error) {
		b, err := s.findBook(r.PathValue("id"))
		if err != nil {
			return nil, err
		}
		return s.bookCatalog(b, r.URL.Query().Get("refresh") == "1")
	}))
	m.HandleFunc("GET /api/books/{id}/chapters/{uid}", s.serial(func(r *http.Request) (any, error) {
		uid, err := strconv.ParseInt(r.PathValue("uid"), 10, 32)
		if err != nil || uid < 0 {
			return nil, problem("INVALID_ID", "无效的章节 ID")
		}
		b, err := s.findBook(r.PathValue("id"))
		if err != nil {
			return nil, err
		}
		q := r.URL.Query()
		data, err := s.read(b, int(uid), q.Get("preview") == "1", q.Get("meta") == "1")
		if err != nil {
			// Do not attribute the previous chapter's source to a cache miss.
			s.mu.Lock()
			s.state.Reading = nil
			s.signal()
			s.mu.Unlock()
		}
		return data, err
	}))
	m.HandleFunc("GET /api/debug/logs", func(w http.ResponseWriter, r *http.Request) {
		s.mu.Lock()
		logs := append([]entry{}, s.logs...)
		s.mu.Unlock()
		reply(w, logs, nil)
	})
	m.HandleFunc("DELETE /api/debug/logs", func(w http.ResponseWriter, r *http.Request) {
		s.mu.Lock()
		s.logs = nil
		s.signal()
		s.mu.Unlock()
		reply(w, map[string]bool{"ok": true}, nil)
	})
	m.HandleFunc("GET /api/events", s.events)
	// Keep the source tree private even when serving a development directory.
	files := map[string]string{"": "index.html", "index.html": "index.html", "debug": "debug/index.html"}
	for _, name := range []string{
		"reader/app.js", "reader/content.js", "reader/downloads.js", "reader/style.css", "shared/dom.js",
		"debug/debug.js", "debug/debug.css", "assets/icon.svg", "assets/landscape.svg",
	} {
		files[name] = name
		files[path.Base(name)] = name // Also serve previously flat asset URLs.
	}
	m.HandleFunc("GET /", func(w http.ResponseWriter, r *http.Request) {
		name, ok := files[strings.TrimPrefix(r.URL.Path, "/")]
		if !ok {
			http.NotFound(w, r)
			return
		}
		http.ServeFileFS(w, r, assets, name)
	})
	return localOnly(m)
}

func localOnly(next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		host, _, err := net.SplitHostPort(r.Host)
		if err != nil {
			host = r.Host
		}
		origin := r.Header.Get("Origin")
		site := r.Header.Get("Sec-Fetch-Site")
		write := r.Method != "GET" && r.Method != "HEAD"
		if (host != "127.0.0.1" && host != "localhost") || (origin != "" && origin != "http://"+r.Host) ||
			(site != "" && site != "same-origin" && site != "none") || (write && r.Header.Get("X-WeRead") != "local") {
			http.Error(w, "local requests only", 403)
			return
		}
		w.Header().Set("Content-Security-Policy", "default-src 'self'; img-src 'self' data:; style-src 'self' 'unsafe-inline'; object-src 'none'; frame-ancestors 'self'; base-uri 'none'")
		w.Header().Set("X-Content-Type-Options", "nosniff")
		w.Header().Set("Cache-Control", "no-store")
		w.Header().Set("Referrer-Policy", "no-referrer")
		next.ServeHTTP(w, r)
	})
}
