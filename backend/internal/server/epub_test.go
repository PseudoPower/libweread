package server

import (
	"archive/zip"
	"bytes"
	"encoding/json"
	"encoding/xml"
	"fmt"
	"io"
	"net/http"
	"net/url"
	"os"
	"path"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"local/weread/backend/internal/demo"
	wr "local/weread/backend/internal/weread"
	"local/weread/webui"
)

func awaitDownload(t *testing.T, s *Server, want string) *download {
	t.Helper()
	timeout := time.After(10 * time.Second)
	for {
		s.mu.Lock()
		d, changed := s.state.Download, s.changed
		s.mu.Unlock()
		if d != nil && d.State != "running" {
			if d.State != want {
				t.Fatalf("want %s, got %+v error %v", want, d, d.Error)
			}
			return d
		}
		select {
		case <-changed:
		case <-timeout:
			t.Fatalf("timeout %+v", d)
		}
	}
}

func getArchive(t *testing.T, h http.Handler, id string) map[string][]byte {
	t.Helper()
	w := request(h, "GET", "/api/books/"+id+"/epub")
	if w.Code != 200 || w.Header().Get("Content-Type") != "application/epub+zip" || !strings.Contains(w.Header().Get("Content-Disposition"), ".epub") {
		t.Fatal(w.Code, w.Header())
	}
	z, err := zip.NewReader(bytes.NewReader(w.Body.Bytes()), int64(w.Body.Len()))
	if err != nil {
		t.Fatal(err)
	}
	files := map[string][]byte{}
	for i, f := range z.File {
		if f.Method != zip.Store || len(f.Extra) > 0 || files[f.Name] != nil || (i == 0 && f.Name != "mimetype") {
			t.Fatal(f.Name)
		}
		r, err := f.Open()
		if err != nil {
			t.Fatal(err)
		}
		data, err := io.ReadAll(r)
		r.Close()
		if err != nil {
			t.Fatal(err)
		}
		files[f.Name] = data
	}
	if string(files["mimetype"]) != "application/epub+zip" || files["META-INF/container.xml"] == nil ||
		files["OEBPS/content.opf"] == nil || files["OEBPS/nav.xhtml"] == nil {
		t.Fatal("incomplete EPUB")
	}
	for name, data := range files {
		if !strings.HasSuffix(name, ".xhtml") && !strings.HasSuffix(name, ".xml") && !strings.HasSuffix(name, ".opf") && !strings.HasSuffix(name, ".svg") {
			continue
		}
		decoder := xml.NewDecoder(bytes.NewReader(data))
		for {
			token, err := decoder.Token()
			if err == io.EOF {
				break
			}
			if err != nil {
				t.Fatalf("%s %v", name, err)
			}
			if start, ok := token.(xml.StartElement); ok {
				for _, a := range start.Attr {
					if a.Name.Local != "href" && a.Name.Local != "src" {
						continue
					}
					ref, fragment, _ := strings.Cut(a.Value, "#")
					target := path.Join(path.Dir(name), ref)
					body, ok := files[target]
					if !ok || fragment != "" && !bytes.Contains(body, []byte(`id="`+fragment+`"`)) {
						t.Fatalf("%s broken link %s", name, a.Value)
					}
				}
			}
		}
	}
	return files
}

func TestLocalEPUBRestart(t *testing.T) {
	dir := t.TempDir()
	open := func() (*Server, http.Handler) {
		s, err := New(filepath.Join(dir, "session.kv"), true, nil)
		if err != nil {
			t.Fatal(err)
		}
		return s, s.Routes(webui.Files)
	}
	s, h := open()
	for _, id := range []string{"mist", "orbit", "city"} {
		check(t, h, "POST", "/api/books/"+id+"/epub", 200, "running")
		d := awaitDownload(t, s, "ready")
		if d.Bytes == 0 || d.Done != d.Total {
			t.Fatal(d)
		}
		files := getArchive(t, h, id)
		if strings.Count(string(files["OEBPS/nav.xhtml"]), "<li>") != d.Total {
			t.Fatal("bad nav")
		}
		if id == "mist" {
			if !bytes.Equal(files["OEBPS/images/i101-0.jpg"], demo.Ferry()) || files["OEBPS/images/i102-0.png"] == nil ||
				!bytes.Contains(files["OEBPS/notes.xhtml"], []byte("农历")) || strings.Contains(string(files["META-INF/weread.json"]), "https://") {
				t.Fatal("missing pictures or footnotes")
			}
		}
		if id == "orbit" && (!bytes.Contains(files["OEBPS/content.opf"], []byte("cover-image")) || files["OEBPS/images/cover.png"] == nil) {
			t.Fatal("missing cover")
		}
	}
	s.Close()
	// Remove every loose image and metadata snapshot. Only EPUB files survive.
	filepath.WalkDir(dir, func(p string, e os.DirEntry, err error) error {
		if err != nil {
			return err
		}
		if !e.IsDir() && !strings.HasSuffix(p, ".epub") {
			if filepath.Ext(p) != ".img" && filepath.Ext(p) != ".json" && e.Name() != ".layout_v2" {
				t.Fatalf("orphaned temp %s", p)
			}
			if err := os.Remove(p); err != nil {
				t.Fatal(err)
			}
		}
		return nil
	})
	s, h = open()
	defer s.Close()
	check(t, h, "GET", "/api/shelf", 200, `"local":true`)
	for _, tc := range []struct {
		id   string
		uid  int
		text string
	}{{"mist", 102, "农历"}, {"orbit", 101, "轨道"}, {"city", 101, "从旧桥出发"}} {
		prefix := "/api/books/" + tc.id
		check(t, h, "GET", prefix+"/chapters", 200, "chapters")
		raw := check(t, h, "GET", fmt.Sprintf("%s/chapters/%d", prefix, tc.uid), 200, tc.text)
		var data wr.Content
		if err := json.Unmarshal([]byte(raw), &data); err != nil || !data.Local {
			t.Fatal(err, raw)
		}
		for _, im := range data.Images {
			if im.Source != "epub" {
				t.Fatal(im)
			}
			check(t, h, "GET", prefix+"/epub/images/"+im.Key, 200, "")
		}
		if tc.id == "mist" && (len(data.Images) != 2 || !strings.Contains(raw, `"type":"footnote"`) || !strings.Contains(raw, `"type":"inlineImage"`)) {
			t.Fatal("lost semantics", raw)
		}
	}
	check(t, h, "GET", "/api/books/orbit/cover", 200, "")
	for _, l := range s.logs {
		if l.Method != "LIB" {
			t.Fatalf("offline network request %+v", l)
		}
	}
	check(t, h, "GET", "/api/books/mist/chapters/101?preview=1", 200, "渡口")
	if s.snapshot().Reading.Local {
		t.Fatal("preview returned complete book")
	}
}

func TestEPUBAbortAndIntegrity(t *testing.T) {
	dir := t.TempDir()
	bad := false
	mock := func(target string, body []byte) (int, []byte) {
		u, _ := url.Parse(target)
		if bad {
			return 200, testZip(`<p>缺少图片<img src="missing.png"/></p>`)
		}
		return 200, testZip("<p>文本 &amp; " + u.Query().Get("chapters") + "</p>")
	}
	c, err := wr.Open(filepath.Join(dir, "session"), mock, nil)
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	if c.DemoLogin() != nil || c.SetCacheDir(dir) != nil {
		t.Fatal("setup")
	}
	b := wr.Book{ID: "book", Title: "A < B & C", Author: "Q & R", Format: "epub", Version: 3}
	p, _ := c.EPUBPath(b)
	start := func() *wr.Writer {
		w, e := c.BeginEPUB(b, 2)
		if e != nil {
			t.Fatal(e)
		}
		return w
	}
	ch := wr.Chapter{UID: 10, Title: "第一章"}
	w := start()
	if err = w.Add(ch); err != nil {
		t.Fatal(err)
	}
	if err = w.Finish(); err == nil {
		t.Fatal("published partial book")
	}
	if _, err := os.Stat(p); !os.IsNotExist(err) {
		t.Fatal("invalid final file")
	}
	w = start()
	for i := 0; i < 2; i++ {
		if err := w.Add(wr.Chapter{UID: 10 + i}); err != nil {
			t.Fatal(err)
		}
	}
	if err := w.Finish(); err != nil {
		t.Fatal(err)
	}
	good, _ := os.ReadFile(p)
	bad = true
	w = start()
	if w.Add(ch) == nil {
		t.Fatal("published missing image")
	}
	w.Abort()
	now, _ := os.ReadFile(p)
	if len(good) == 0 || !bytes.Equal(now, good) {
		t.Fatal("old copy lost")
	}
	now[bytes.Index(now, []byte("文本"))] ^= 1
	if err := os.WriteFile(p, now, 0600); err != nil {
		t.Fatal(err)
	}
	if _, err := c.ReadEPUB(b, ch); err == nil {
		t.Fatal("CRC error accepted")
	}
	b.Version++
	if _, err := c.ReadEPUB(b, ch); err == nil {
		t.Fatal("version collision")
	}
}

func TestEPUBMemoryByChapter(t *testing.T) {
	dir := t.TempDir()
	payload := testZip("<p>" + strings.Repeat("山海来信。", 1200) + "</p>")
	mock := func(string, []byte) (int, []byte) { return 200, payload }
	c, err := wr.Open(filepath.Join(dir, "session"), mock, nil)
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	if c.DemoLogin() != nil || c.SetCacheDir(dir) != nil {
		t.Fatal("setup")
	}
	b := wr.Book{ID: "long", Version: 1, Title: "多章样例", Format: "epub"}
	baseline := c.Metrics().Live
	const count = 512
	w, err := c.BeginEPUB(b, count)
	if err != nil {
		t.Fatal(err)
	}
	defer w.Abort()
	var first wr.Metrics
	for i := 1; i <= count; i++ {
		if err := w.Add(wr.Chapter{UID: i}); err != nil {
			t.Fatal(err)
		}
		if i == 1 {
			first = c.Metrics()
		}
		if m := c.Metrics(); m.Live != first.Live || m.Peak > first.Peak+4096 {
			t.Fatalf("heap growth after %d chapters: first=%+v now=%+v", i, first, m)
		}
	}
	if err = w.Finish(); err != nil {
		t.Fatal(err)
	}
	path, err := c.EPUBPath(b)
	if err != nil {
		t.Fatal(err)
	}
	fi, err := os.Stat(path)
	if err != nil {
		t.Fatal(err)
	}
	if fi.Size() <= 8<<20 || c.Metrics().Live != baseline {
		t.Fatal(fi.Size(), c.Metrics())
	}
	t.Logf("%d chapters, %d bytes, C HAL baseline=%d, peak after first chapter=%d, final peak=%d", count, fi.Size(), baseline, first.Peak, c.Metrics().Peak)
	reader, err := wr.Open(filepath.Join(dir, "session"), mock, nil)
	if err != nil {
		t.Fatal(err)
	}
	defer reader.Close()
	if reader.DemoLogin() != nil || reader.SetCacheDir(dir) != nil {
		t.Fatal("setup")
	}
	data, err := reader.ReadEPUB(b, wr.Chapter{UID: count})
	if err != nil || len(data.Text) != 18000 {
		t.Fatal(err, len(data.Text))
	}
	t.Logf("last chapter C HAL peak=%d", reader.Metrics().Peak)
}

func TestCancelEPUBTask(t *testing.T) {
	s, h := setup(t, true, nil)
	entered, resume := make(chan struct{}), make(chan struct{})
	unblock := func() {
		select {
		case <-resume:
		default:
			close(resume)
		}
	}
	defer unblock()
	c, err := wr.Open(s.path, func(target string, body []byte) (int, []byte) {
		if strings.Contains(target, "chapterdownload") {
			select {
			case <-entered:
			default:
				close(entered)
			}
			<-resume
		}
		return demo.Request(target, body)
	}, nil)
	if err != nil {
		t.Fatal(err)
	}
	dir := t.TempDir()
	if c.DemoLogin() != nil || c.SetCacheDir(dir) != nil {
		t.Fatal("setup")
	}
	s.client.Close()
	s.client = c
	check(t, h, "POST", "/api/books/mist/epub", 200, "running")
	select {
	case <-entered:
	case <-time.After(5 * time.Second):
		t.Fatal("no chapter request")
	}
	check(t, h, "GET", "/api/status", 200, `"total":6`)
	check(t, h, "POST", "/api/books/orbit/epub", 409, "BUSY")
	check(t, h, "DELETE", "/api/books/mist/epub/task", 200, "ok")
	unblock()
	awaitDownload(t, s, "canceled")
	check(t, h, "GET", "/api/books/mist/epub", 404, "BOOK_NOT_FOUND")
	var matches []string
	filepath.WalkDir(dir, func(p string, e os.DirEntry, err error) error {
		if err == nil && !e.IsDir() && strings.Contains(e.Name(), ".epub") {
			matches = append(matches, p)
		}
		return nil
	})
	if len(matches) > 0 {
		t.Fatal(matches)
	}
	check(t, h, "POST", "/api/books/mist/epub", 200, "running")
	awaitDownload(t, s, "ready")
}
