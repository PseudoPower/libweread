package server

import (
	"context"
	"encoding/json"
	"fmt"
	"net/http"
	"net/http/httptest"
	"net/url"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"local/weread/backend/internal/demo"
	wr "local/weread/backend/internal/weread"
	"local/weread/webui"
)

func request(h http.Handler, method, path string) *httptest.ResponseRecorder {
	r := httptest.NewRequest(method, "http://127.0.0.1:8080"+path, nil)
	r.Header.Set("X-WeRead", "local")
	w := httptest.NewRecorder()
	h.ServeHTTP(w, r)
	return w
}
func check(t *testing.T, h http.Handler, method, path string, code int, contains string) string {
	t.Helper()
	w := request(h, method, path)
	if w.Code != code || !strings.Contains(w.Body.String(), contains) {
		t.Fatalf("%s %s: %d %s", method, path, w.Code, w.Body)
	}
	return w.Body.String()
}
func setup(t *testing.T, offline bool, mock wr.Mock) (*Server, http.Handler) {
	t.Helper()
	s, err := New(filepath.Join(t.TempDir(), "session.kv"), offline, mock)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(s.Close)
	return s, s.Routes(webui.Files)
}
func TestOfflineReader(t *testing.T) {
	s, h := setup(t, true, nil)
	check(t, h, "GET", "/", 200, "WeRead")
	check(t, h, "GET", "/debug", 200, "请求记录")
	check(t, h, "GET", "/assets.go", 404, "")
	check(t, h, "GET", "/api/status", 200, `"mode":"demo"`)
	check(t, h, "POST", "/api/auth/start", 409, "OFFLINE")
	check(t, h, "GET", "/api/shelf", 200, "山海来信")
	before := check(t, h, "GET", "/api/debug/logs", 200, "/shelf/syncbook")
	check(t, h, "GET", "/api/shelf", 200, "山海来信")
	if request(h, "GET", "/api/debug/logs").Body.String() != before {
		t.Fatal("unexpected fetch on cache hit")
	}
	check(t, h, "GET", "/api/shelf?mode=full", 200, `"full":true`)
	check(t, h, "GET", "/api/books/mist/chapters", 200, "雾中的渡口")
	raw := check(t, h, "GET", "/api/books/mist/chapters/101", 200, "天刚蒙蒙亮")
	var data wr.Content
	if err := json.Unmarshal([]byte(raw), &data); err != nil || !strings.Contains(data.Source, "<p>") || strings.Contains(data.Text, "<p>") || !strings.Contains(data.Text, "\n\n") {
		t.Fatalf("bad text extraction: %v", err)
	}
	if len(check(t, h, "GET", "/api/books/mist/chapters/101?preview=1&meta=1", 200, "天刚蒙蒙亮")) >= len(raw) {
		t.Fatal("preview should be shorter")
	}
	check(t, h, "GET", "/api/books/city/chapters/101", 200, "从旧桥出发")
	check(t, h, "GET", "/api/status", 200, "沿河向西")
	check(t, h, "GET", "/api/books/city/chapters/999", 404, "CHAPTER_NOT_FOUND")
	check(t, h, "GET", "/api/books/invalid%26book/chapters", 400, "INVALID_ID")
	check(t, h, "GET", "/api/books/mist/chapters/2147483648", 400, "INVALID_ID")
	check(t, h, "GET", "/api/books/other/chapters", 404, "BOOK_NOT_FOUND")
	check(t, h, "DELETE", "/api/debug/logs", 200, "ok")
	check(t, h, "GET", "/api/debug/logs", 200, "[]")
	if _, err := os.Stat(s.path); !os.IsNotExist(err) {
		t.Fatal("demo touched session file")
	}
}

func TestLocalOnly(t *testing.T) {
	_, h := setup(t, true, nil)
	for _, tc := range []struct{ method, host, origin string }{
		{"GET", "another.site", ""}, {"GET", "localhost", "https://another.site"}, {"POST", "127.0.0.1", ""},
	} {
		w := httptest.NewRecorder()
		req := httptest.NewRequest(tc.method, "http://"+tc.host+"/api/auth/logout", nil)
		req.Header.Set("Origin", tc.origin)
		h.ServeHTTP(w, req)
		if w.Code != 403 {
			t.Errorf("%+v: %d", tc, w.Code)
		}
	}
}

func TestSerialization(t *testing.T) {
	s, h := setup(t, true, nil)
	var wg sync.WaitGroup
	for i := 0; i < 40; i++ {
		wg.Add(1)
		go func(i int) {
			defer wg.Done()
			paths := []string{"/api/shelf?refresh=1", "/api/books/mist/chapters/103", "/api/status", "/api/debug/logs", "/api/books/island/chapters/101"}
			w := request(h, "GET", paths[i%len(paths)])
			if w.Code != 200 || !json.Valid(w.Body.Bytes()) {
				t.Errorf("%d invalid response", i)
			}
		}(i)
	}
	wg.Wait()
	if st := s.snapshot(); st.Memory.Live == 0 || st.Memory.Peak <= st.Memory.Live {
		t.Fatal("missing allocator data")
	}
}

func waitPhase(t *testing.T, s *Server, phase string) {
	t.Helper()
	limit := time.NewTimer(3 * time.Second)
	defer limit.Stop()
	for {
		s.mu.Lock()
		st, changed := s.state, s.changed
		s.mu.Unlock()
		if st.Phase == phase && st.Mode == "live" {
			return
		}
		select {
		case <-changed:
		case <-limit.C:
			t.Fatalf("wanted %s, got %+v", phase, st)
		}
	}
}
func TestAuth(t *testing.T) {
	for _, finish := range []string{"ready", "expired", "canceled"} {
		t.Run(finish, func(t *testing.T) {
			unblock := make(chan struct{})
			var once sync.Once
			proceed := func() { once.Do(func() { close(unblock) }) }
			var poll, read atomic.Int32
			mock := func(target string, body []byte) (int, []byte) {
				u, _ := url.Parse(target)
				switch u.Path {
				case "/wxticket":
					return 200, []byte(`{"timeStamp":"12345","signature":"secret-signature"}`)
				case "/connect/sdk/qrconnect":
					return 200, []byte(`{"errcode":0,"uuid":"secret-uuid","qrcode":{"qrcodebase64":"iVBORw0KGgo="}}`)
				case "/connect/l/qrconnect":
					if poll.Add(1) == 1 {
						return 200, []byte(`{"wx_errcode":404}`)
					}
					<-unblock
					if finish == "expired" {
						return 200, []byte(`{"wx_errcode":402}`)
					}
					return 200, []byte(`{"wx_errcode":405,"wx_code":"secret-code"}`)
				case "/login":
					var login struct{ Code, DeviceName string }
					if json.Unmarshal(body, &login) != nil || login.Code != "secret-code" || login.DeviceName != "eink" {
						t.Error("malformed login")
					}
					return 200, []byte(`{"vid":123,"name":"测试","accessToken":"secret-token","refreshToken":"secret-refresh"}`)
				case "/book/chapterdownload":
					if read.Add(1) == 1 {
						return 499, []byte(`{"errcode":-2063,"errmsg":"secret-data","info":{"bookVersion":2}}`)
					}
					if u.Query().Get("bookVersion") != "2" {
						t.Error("version not updated")
					}
				}
				return demo.Request(target, body)
			}
			s, h := setup(t, false, mock)
			defer proceed()
			check(t, h, "POST", "/api/auth/start", 200, "live")
			waitPhase(t, s, "scanned")
			check(t, h, "GET", "/api/auth/qr", 200, "PNG")
			check(t, h, "GET", "/api/auth/status", 200, "scanned")
			check(t, h, "POST", "/api/auth/start", 409, "BUSY")
			check(t, h, "GET", "/api/shelf", 401, "NOT_LOGGED_IN")
			if finish == "canceled" {
				check(t, h, "POST", "/api/auth/cancel", 200, "")
			}
			proceed()
			waitPhase(t, s, finish)
			check(t, h, "GET", "/api/auth/qr", 404, "")
			if finish == "ready" {
				check(t, h, "GET", "/api/books/mist/chapters/101", 200, `"version":2`)
				if read.Load() != 2 {
					t.Fatal("invalid retry count")
				}
				check(t, h, "POST", "/api/auth/logout", 200, "ok")
				check(t, h, "GET", "/api/shelf", 401, "NOT_LOGGED_IN")
			}
			for _, path := range []string{"/api/status", "/api/debug/logs"} {
				if strings.Contains(check(t, h, "GET", path, 200, ""), "secret-") {
					t.Errorf("credentials leaked into %s", path)
				}
			}
			check(t, h, "POST", "/api/auth/demo", 200, "demo")
		})
	}
}

func TestEvents(t *testing.T) {
	s, h := setup(t, true, nil)
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	r := httptest.NewRequest("GET", "http://localhost/api/events", nil).WithContext(ctx)
	w := httptest.NewRecorder()
	done := make(chan struct{})
	go func() { h.ServeHTTP(w, r); close(done) }()
	for i := 0; i < 310; i++ {
		s.record(wr.Trace{Path: fmt.Sprint(i)})
	}
	cancel()
	<-done
	if !w.Flushed || !strings.Contains(w.Body.String(), "data: ") {
		t.Fatal("missing SSE snapshot")
	}
	if len(s.logs) != 300 || s.logs[0].Path != "10" {
		t.Fatal("unbounded history")
	}
}

func TestPOSIXSessionIsolation(t *testing.T) {
	path := filepath.Join(t.TempDir(), "session.kv")
	fixture := []byte("vid=123\naccess_token=secret-token\nrefresh_token=secret-refresh\nuser_name=本地用户\n")
	if err := os.WriteFile(path, fixture, 0600); err != nil {
		t.Fatal(err)
	}
	offline, err := New(path, true, nil)
	if err != nil {
		t.Fatal(err)
	}
	if offline.snapshot().User != "离线演示" {
		t.Error("read real session in demo")
	}
	offline.client.Logout()
	offline.Close()
	saved, err := os.ReadFile(path)
	if err != nil || string(saved) != string(fixture) {
		t.Fatal("demo modified real session")
	}

	live, err := New(path, false, nil)
	if err != nil {
		t.Fatal(err)
	}
	defer live.Close()
	h := live.Routes(webui.Files)
	st := check(t, h, "GET", "/api/status", 200, "本地用户")
	if strings.Contains(st, "secret-") {
		t.Fatal("token exposed")
	}
	check(t, h, "POST", "/api/auth/demo", 409, "SIGNED_IN")
	check(t, h, "POST", "/api/auth/logout", 200, "ok")
	saved, err = os.ReadFile(path)
	if err != nil || strings.Contains(string(saved), "secret-") {
		t.Fatal("logout left session")
	}
}

func TestQRResponseEscapesAndFailureStage(t *testing.T) {
	for _, tc := range []struct{ stage, encoded string }{
		{"wr_auth_start_qr", "invalid!"},
		{"wr_auth_poll_qr", `\/9j\/4AAQ`},
	} {
		t.Run(tc.stage, func(t *testing.T) {
			mock := func(target string, body []byte) (int, []byte) {
				u, _ := url.Parse(target)
				switch u.Path {
				case "/wxticket":
					return 200, []byte(`{"timeStamp":"12345","signature":"secret"}`)
				case "/connect/sdk/qrconnect":
					return 200, []byte(`{"errcode":0,"uuid":"mock","qrcode":{"qrcodebase64":"` + tc.encoded + `"}}`)
				}
				return 200, []byte("invalid response")
			}
			s, h := setup(t, false, mock)
			check(t, h, "POST", "/api/auth/start", 200, "live")
			waitPhase(t, s, "error")
			st := s.snapshot()
			if st.FailedAt != tc.stage || st.Error == nil || st.Error.Name != "WR_ERR_JSON" {
				t.Fatalf("unexpected error %+v", st)
			}
			logs := check(t, h, "GET", "/api/debug/logs", 200, tc.stage)
			if strings.Contains(logs, "wr_auth_login") {
				t.Fatal("reported a login exchange that never ran")
			}
		})
	}
}

func TestShelfFiltersLectures(t *testing.T) {
	var syncbookReq string
	mock := func(target string, body []byte) (int, []byte) {
		u, _ := url.Parse(target)
		switch u.Path {
		case "/wxticket":
			return 200, []byte(`{"timeStamp":"12345","signature":"sig"}`)
		case "/connect/sdk/qrconnect":
			return 200, []byte(`{"errcode":0,"uuid":"u","qrcode":{"qrcodebase64":"iVBORw0KGgo="}}`)
		case "/connect/l/qrconnect":
			return 200, []byte(`{"wx_errcode":405,"wx_code":"c"}`)
		case "/login":
			return 200, []byte(`{"vid":123,"name":"测试","accessToken":"tok","refreshToken":"ref"}`)
		case "/shelf/sync":
			return 200, []byte(`{"synckey":9,"bookCount":2,"bookIds":[{"bookId":"CB_upload","type":0},{"bookId":"L999","type":1}]}`)
		case "/shelf/syncbook":
			syncbookReq = string(body)
			return 200, []byte(`{"books":[{"bookId":"CB_upload","title":"自传文本","author":"","format":"txt","version":0,"chapterSize":0,"cover":"https://weread-1258476243.file.myqcloud.com/app/assets/bookcover/book_cover_default_imported_eink.png"}],"bookProgress":[]}`)
		}
		return demo.Request(target, body)
	}
	s, h := setup(t, false, mock)
	check(t, h, "POST", "/api/auth/start", 200, "live")
	waitPhase(t, s, "ready")
	body := check(t, h, "GET", "/api/shelf", 200, "CB_upload")
	if strings.Contains(syncbookReq, "L999") || strings.Contains(body, "L999") {
		t.Fatalf("lecture entry leaked: req=%s body=%s", syncbookReq, body)
	}
}
