package server

import (
	"bytes"
	"encoding/json"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"local/weread/backend/internal/demo"
	wr "local/weread/backend/internal/weread"
	"local/weread/webui"
)

func TestOfflinePauseRestart(t *testing.T) {
	root := t.TempDir()
	open := func() (*Server, http.Handler) {
		s, err := New(filepath.Join(root, "sample"), true, nil)
		if err != nil {
			t.Fatal(err)
		}
		return s, s.Routes(webui.Files)
	}
	const path = "/api/books/orbit"
	s, h := open()
	check(t, h, "POST", path+"/offline", 200, "running")
	deadline := time.After(5 * time.Second)
	for {
		s.mu.Lock()
		d, changed := s.state.Download, s.changed
		s.mu.Unlock()
		if d.Done == 1 {
			break
		}
		select {
		case <-changed:
		case <-deadline:
			t.Fatal("first chapter not saved", d)
		}
	}
	check(t, h, "DELETE", path+"/epub/task", 400, "NO_TASK")
	check(t, h, "POST", path+"/epub", 409, "BUSY")
	check(t, h, "DELETE", path+"/offline/task", 200, "ok")
	if d := awaitDownload(t, s, "paused"); d.Done != 1 || d.Bytes == 0 {
		t.Fatal(d)
	}
	check(t, h, "GET", path+"/offline", 200, `"uids":[101]`)
	s.Close()

	// Only the chapter file, manifest and torn journal survive a restart.
	filepath.WalkDir(filepath.Join(root, "demo-cache"), func(file string, e os.DirEntry, err error) error {
		if err != nil || e.IsDir() {
			return err
		}
		name := e.Name()
		switch {
		case strings.HasPrefix(name, "offline.") && strings.HasSuffix(name, ".jsonl"):
			f, err := os.OpenFile(file, os.O_WRONLY|os.O_APPEND, 0600)
			if err != nil {
				t.Fatal(err)
			}
			if _, err = f.WriteString(`{"uid":102,"bytes":1,"crc32":123}`); err != nil {
				t.Fatal(err)
			}
			f.Close()
		case (strings.HasPrefix(name, "offline.") && strings.HasSuffix(name, ".json")), strings.HasSuffix(name, ".wrc"):
			data, err := os.ReadFile(file)
			if err != nil || bytes.Contains(data, []byte("https://")) || bytes.Contains(data, []byte("accessToken")) {
				t.Fatal(file, err)
			}
		default:
			if err := os.Remove(file); err != nil {
				t.Fatal(err)
			}
		}
		return nil
	})
	s, h = open()
	defer s.Close()
	check(t, h, "POST", "/api/debug/network?offline=1", 200, `"networkOff":true`)
	check(t, h, "GET", "/api/shelf", 200, "星际漫游手记")
	check(t, h, "GET", path+"/chapters", 200, "蓝色的夜晚")
	check(t, h, "GET", path+"/offline", 200, `"state":"paused"`)
	check(t, h, "GET", path+"/offline", 200, `"uids":[101]`)
	check(t, h, "GET", path+"/chapters/101", 200, `"origin":"cache"`)
	img := request(h, "GET", path+"/offline/101/images/i101-0.png")
	if !bytes.Equal(img.Body.Bytes(), demo.Planet()) {
		t.Fatal("embedded image lost")
	}
	check(t, h, "GET", path+"/offline/102/images/i101-0.png", 404, "IMAGE_NOT_FOUND")
	check(t, h, "GET", path+"/chapters/102", 404, "CACHE_MISS")
	check(t, h, "GET", path+"/chapters/101?preview=1", 409, "NETWORK_OFF")
	check(t, h, "GET", path+"/chapters/101?meta=1", 409, "NETWORK_OFF")
	check(t, h, "POST", path+"/offline", 409, "NETWORK_OFF")
	check(t, h, "POST", path+"/epub", 409, "NETWORK_OFF")
	for _, row := range s.logs {
		if row.Method != "LIB" {
			t.Fatalf("unexpected external request %+v", row)
		}
	}

	check(t, h, "POST", "/api/debug/network?offline=0", 200, `"networkOff":false`)
	check(t, h, "POST", path+"/offline", 200, "running")
	d := awaitDownload(t, s, "ready")
	if d.Done != 3 || d.Total != 3 {
		t.Fatal(d)
	}
	count := 0
	for _, row := range s.logs {
		if row.Path == "/book/chapterdownload" {
			count++
		}
	}
	if count != 2 {
		t.Fatalf("requested %d chapters, expected 2", count)
	}
	check(t, h, "GET", path+"/offline", 200, `"uids":[101,102,103]`)
	check(t, h, "GET", path+"/chapters/101?preview=1", 200, `"origin":"online"`)
	check(t, h, "GET", path+"/epub", 404, "BOOK_NOT_FOUND")
	check(t, h, "POST", path+"/epub", 200, "running")
	awaitDownload(t, s, "ready")
	check(t, h, "POST", "/api/debug/network?offline=1", 200, `"networkOff":true`)
	check(t, h, "GET", path+"/chapters/101", 200, `"origin":"epub"`)
	b, err := s.findBook("orbit")
	if err != nil {
		t.Fatal(err)
	}
	epub, err := s.client.EPUBPath(*b)
	if err != nil || os.Remove(epub) != nil {
		t.Fatal("remove test EPUB", err)
	}
	check(t, h, "GET", path+"/chapters/101", 200, `"origin":"cache"`)
	check(t, h, "POST", "/api/auth/logout", 200, "ok")
	check(t, h, "GET", path+"/chapters/101", 401, "WR_ERR_NOT_LOGGED_IN")
}

// Exercise live-mode scheduling with a local HTTP fixture and a private cache.
func offlineFixture(t *testing.T, mock wr.Mock) (*Server, http.Handler) {
	t.Helper()
	s, h := setup(t, true, mock)
	if err := s.switchClient(false); err != nil {
		t.Fatal(err)
	}
	if err := s.client.DemoLogin(); err != nil {
		t.Fatal(err)
	}
	s.syncLocked()
	return s, h
}

func TestOfflineDamageAndRetry(t *testing.T) {
	const path = "/api/books/mist"
	var calls []string
	deny := true
	s, h := offlineFixture(t, func(target string, body []byte) (int, []byte) {
		u, _ := url.Parse(target)
		if u.Path == "/book/chapterdownload" {
			q := u.Query()
			if q.Get("offline") != "1" || q.Get("preview") != "0" {
				t.Error("expected a full offline request")
			}
			uid := q.Get("chapters")
			calls = append(calls, uid)
			if uid == "102" && deny {
				return 402, []byte(`{"errcode":-2020}`)
			}
			if uid == "103" && len(calls) == 4 {
				return 503, []byte(`{"errcode":-99999}`)
			}
		}
		return demo.Request(target, body)
	})
	check(t, h, "POST", path+"/offline", 200, "running")
	d := awaitDownload(t, s, "failed")
	if d.Error.Name != "WR_ERR_NEED_PAY" || d.Done != 1 || len(calls) != 2 {
		t.Fatal(d, calls)
	}
	s.plan = nil
	check(t, h, "GET", path+"/offline", 200, "WR_ERR_NEED_PAY")
	deny = false
	check(t, h, "POST", path+"/offline", 200, "running")
	d = awaitDownload(t, s, "ready")
	if d.Done != 6 || strings.Join(calls, ",") != "101,102,102,103,103,104,105,106" {
		t.Fatal(calls, d)
	}
	check(t, h, "POST", "/api/debug/network?offline=1", 200, "networkOff")
	raw := check(t, h, "GET", path+"/chapters/102", 200, "农历")
	var data wr.Content
	if json.Unmarshal([]byte(raw), &data) != nil || data.Origin != "cache" || len(data.Images) != 2 || !strings.Contains(raw, `"type":"inlineImage"`) {
		t.Fatal(raw)
	}
	for _, im := range data.Images {
		if im.Source != "offline" {
			t.Fatal(im)
		}
		check(t, h, "GET", path+"/offline/102/images/"+im.Key, 200, "")
	}
	// Damage only the image bytes, leaving the chapter body, file length and
	// directory intact. The receipt must catch this before serving the text.
	var files []string
	filepath.WalkDir(filepath.Join(filepath.Dir(s.plan.path), "chapters"), func(p string, e os.DirEntry, err error) error {
		if err == nil && !e.IsDir() && strings.HasSuffix(e.Name(), ".wrc") {
			files = append(files, p)
		}
		return nil
	})
	damaged := false
	for _, file := range files {
		buf, err := os.ReadFile(file)
		if err != nil {
			t.Fatal(err)
		}
		if i := bytes.Index(buf, demo.Ferry()); i >= 0 && bytes.Contains(buf, []byte("c101.xhtml")) {
			buf[i+18] ^= 1
			if err = os.WriteFile(file, buf, 0600); err != nil {
				t.Fatal(err)
			}
			damaged = true
		}
	}
	if !damaged {
		t.Fatal("test image not found")
	}
	check(t, h, "GET", path+"/chapters/101", 409, "CACHE_CORRUPT")
	check(t, h, "GET", path+"/offline", 200, `"done":5`)
	check(t, h, "GET", path+"/chapters/102", 200, `"origin":"cache"`)
	check(t, h, "POST", "/api/debug/network?offline=0", 200, "networkOff")
	calls = nil
	check(t, h, "POST", path+"/offline", 200, "running")
	awaitDownload(t, s, "ready")
	if strings.Join(calls, ",") != "101" {
		t.Fatal(calls)
	}
	check(t, h, "GET", path+"/chapters/101", 200, "白石渡")
	b := s.plan.Book
	b.Version++
	if s.planFor(b) != nil {
		t.Fatal("stale manifest")
	}
	if _, err := s.client.ReadCached(b, wr.Chapter{UID: 101}); err == nil {
		t.Fatal("stale chapter")
	}
}

func TestOfflineTXTAndGate(t *testing.T) {
	var calls int
	s, h := offlineFixture(t, func(target string, body []byte) (int, []byte) {
		calls++
		return demo.Request(target, body)
	})
	check(t, h, "POST", "/api/books/city/offline", 200, "running")
	awaitDownload(t, s, "ready")
	check(t, h, "POST", "/api/debug/network?offline=1", 200, "networkOff")
	n := calls
	check(t, h, "GET", "/api/books/city/chapters/101", 200, "从旧桥出发")
	if _, err := s.client.Read(s.plan.Book, wr.Chapter{UID: 101}, false, false); err == nil || calls != n {
		t.Fatal("network gate was bypassed")
	}
}

func TestOfflineMemoryByChapter(t *testing.T) {
	payload := testZip("<p>" + strings.Repeat("山海来信。", 1200) + "</p>")
	s, _ := offlineFixture(t, func(string, []byte) (int, []byte) { return 200, payload })
	b := wr.Book{ID: "long", Version: 1, Format: "epub"}
	baseline := s.client.Metrics().Live
	var first uint64
	var size uint64
	const count = 512
	for i := 1; i <= count; i++ {
		ch := wr.Chapter{UID: i}
		if err := s.client.CacheChapter(b, ch); err != nil {
			t.Fatal(err)
		}
		stat, err := s.client.CachedStat(b, i)
		if err != nil {
			t.Fatal(err)
		}
		size += uint64(stat.Bytes)
		if i == 1 || i == count {
			data, err := s.client.ReadCached(b, ch)
			if err != nil || len(data.Text) != 18000 {
				t.Fatal(err, len(data.Text))
			}
		}
		m := s.client.Metrics()
		if i == 1 {
			first = m.Peak
		}
		if m.Live != baseline || m.Peak > first+4096 {
			t.Fatal(i, m)
		}
	}
	if size <= 8<<20 {
		t.Fatal(size)
	}
	t.Logf("%d chapters, %d bytes, C HAL baseline=%d, first peak=%d, final peak=%d", count, size, baseline, first, s.client.Metrics().Peak)
}

func TestCacheOneChapterThenComplete(t *testing.T) {
	var uids []string
	s, h := offlineFixture(t, func(target string, body []byte) (int, []byte) {
		u, _ := url.Parse(target)
		if u.Path == "/book/chapterdownload" {
			uids = append(uids, u.Query().Get("chapters"))
		}
		return demo.Request(target, body)
	})
	const path = "/api/books/mist"
	check(t, h, "POST", path+"/offline?uid=-1", 400, "INVALID_ID")
	check(t, h, "POST", path+"/offline?uid=102", 200, "running")
	awaitDownload(t, s, "paused")
	check(t, h, "GET", path+"/offline", 200, "[102]")
	check(t, h, "POST", "/api/debug/network?offline=1", 200, "networkOff")
	check(t, h, "GET", path+"/chapters/102", 200, "农历")
	check(t, h, "GET", path+"/chapters/101", 404, "CACHE_MISS")
	if s.snapshot().Reading != nil {
		t.Fatal("showing stale source")
	}
	check(t, h, "POST", "/api/debug/network?offline=0", 200, "networkOff")
	check(t, h, "POST", path+"/offline", 200, "running")
	awaitDownload(t, s, "ready")
	if strings.Join(uids, ",") != "102,101,103,104,105,106" {
		t.Fatal(uids)
	}
}
