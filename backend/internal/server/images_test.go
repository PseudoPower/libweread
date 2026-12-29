package server

import (
	"archive/zip"
	"bytes"
	"encoding/binary"
	"encoding/json"
	"hash/crc32"
	"image"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"local/weread/backend/internal/demo"
	wr "local/weread/backend/internal/weread"
	"local/weread/webui"
)

func illustrated(t *testing.T, h http.Handler, book, source string) wr.Image {
	t.Helper()
	body := check(t, h, "GET", "/api/books/"+book+"/chapters/101", 200, "images")
	var c wr.Content
	if err := json.Unmarshal([]byte(body), &c); err != nil || len(c.Images) != 1 {
		t.Fatalf("%v %s", err, body)
	}
	pic := c.Images[0]
	if pic.Source != source || pic.Offset <= 0 || pic.Offset >= len(c.Text) ||
		!strings.HasPrefix(c.Text[pic.Offset:], "\n\n") || !strings.HasSuffix(c.Text[:pic.Offset], "。") {
		t.Fatalf("bad picture position/source %+v in %q", pic, c.Text)
	}
	return pic
}

func TestIllustratedReader(t *testing.T) {
	_, h := setup(t, true, nil)
	for _, tc := range []struct{ book, source, mime string }{{"mist", "tar", "jpeg"}, {"orbit", "embedded", "png"}} {
		pic := illustrated(t, h, tc.book, tc.source)
		if len(pic.Key) != 32 || pic.Alt == "" {
			t.Fatal(pic)
		}
		img := request(h, "GET", "/api/images/"+pic.Key)
		config, format, err := image.DecodeConfig(img.Body)
		if err != nil || format != tc.mime || config.Width < 600 || img.Header().Get("Content-Type") != "image/"+format {
			t.Fatalf("invalid image: %v %s", err, format)
		}
		if hit := illustrated(t, h, tc.book, "cache"); hit.Key != pic.Key {
			t.Fatal("wrong cache key")
		}
		preview := check(t, h, "GET", "/api/books/"+tc.book+"/chapters/101?preview=1", 200, "text")
		if strings.Contains(preview, "images") {
			t.Fatal("preview has full images")
		}
	}
	if _, format, err := image.DecodeConfig(request(h, "GET", "/api/books/orbit/cover").Body); err != nil || format != "png" {
		t.Fatal(err, format)
	}
	check(t, h, "GET", "/api/books/mist/cover", 404, "IMAGE_NOT_FOUND")
	check(t, h, "GET", "/api/images/invalid", 400, "INVALID_ID")
	check(t, h, "GET", "/api/images/"+strings.Repeat("0", 32), 404, "IMAGE_NOT_FOUND")
	for _, path := range []string{"/api/status", "/api/debug/logs", "/api/shelf", "/api/books/mist/chapters"} {
		raw := check(t, h, "GET", path, 200, "")
		if strings.Contains(raw, "res.weread") || strings.Contains(raw, "ferry.tar") {
			t.Fatal("leaked CDN details", path)
		}
	}
}

func TestCacheRestartAndRefresh(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, "session.kv")
	run := func() *Server {
		s, err := New(path, true, nil)
		if err != nil {
			t.Fatal(err)
		}
		return s
	}
	s := run()
	pic := illustrated(t, s.Routes(webui.Files), "mist", "tar")
	s.Close()
	s = run()
	defer s.Close()
	h := s.Routes(webui.Files)
	if hit := illustrated(t, h, "mist", "cache"); hit.Key != pic.Key {
		t.Fatal("wrong restarted cache key")
	}
	logs := check(t, h, "GET", "/api/debug/logs", 200, "/book/chapterdownload")
	if strings.Contains(logs, "/shelf/") || strings.Contains(logs, "/book/chapterInfos") || strings.Contains(logs, "/resource") {
		t.Fatal(logs)
	}
	check(t, h, "GET", "/api/shelf?refresh=1", 200, "mist")
	check(t, h, "GET", "/api/books/mist/chapters?refresh=1", 200, "hasTar")
	check(t, h, "GET", "/api/debug/logs", 200, "/shelf/syncbook")
	check(t, h, "GET", "/api/debug/logs", 200, "/book/chapterInfos")
	files, _ := filepath.Glob(filepath.Join(dir, "demo-cache", "*", "cache", "img", pic.Key+".img"))
	if len(files) != 1 {
		t.Fatal(files)
	}
	if err := os.WriteFile(files[0], []byte("truncated"), 0600); err != nil {
		t.Fatal(err)
	}
	check(t, h, "GET", "/api/images/"+pic.Key, 404, "IMAGE_NOT_FOUND")
	illustrated(t, h, "mist", "tar")
	check(t, h, "POST", "/api/auth/logout", 200, "ok")
	check(t, h, "GET", "/api/images/"+pic.Key, 401, "NOT_LOGGED_IN")
}

func testZip(html string) []byte {
	var buf bytes.Buffer
	w := zip.NewWriter(&buf)
	f, _ := w.Create("text/chapter.xhtml")
	f.Write([]byte(html))
	w.Close()
	return buf.Bytes()
}

func TestImageRequests(t *testing.T) {
	dir := t.TempDir()
	var resources []string
	mock := func(target string, body []byte) (int, []byte) {
		u, _ := url.Parse(target)
		switch u.Path {
		case "/book/chapterdownload":
			return 200, testZip(`<head><img src="https://res.weread.qq.com/head"/></head>
<p>开始</p><!--<img src="x"/>--><script><img src='x'></script>
<IMG title="a>b" SRC='https://res.weread.qq.com/wrepub/test.png?a=1&amp;b=2' alt="示例 &amp; 图"/>
<svg><image xlink:href="https://cdn.weread.qq.com/bad.png"/></svg>
<img src="https://res.weread.qq.com.evil.example/test"/>
<img src="https://res.weread.qq.com@127.0.0.1/test"/>
<img src="file:///etc/hosts"/><img src="../../bad.png"/><p>结束</p>`)
		case "/wrepub/test.png":
			resources = append(resources, u.RequestURI())
			return 200, demo.Planet()
		case "/bad.png":
			resources = append(resources, u.RequestURI())
			return 200, []byte("<html>not a PNG</html>")
		}
		t.Errorf("unexpected request %s", target)
		return 500, nil
	}
	c, err := wr.Open(filepath.Join(dir, "demo"), mock, nil)
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	if err = c.DemoLogin(); err != nil {
		t.Fatal(err)
	}
	if err = c.SetCacheDir(dir); err != nil {
		t.Fatal(err)
	}
	book := wr.Book{ID: "one", Version: 1, Format: "epub"}
	chapter := wr.Chapter{UID: 9, Tar: "https://localhost/private"}
	read := func(preview bool) wr.Image {
		t.Helper()
		data, err := c.Read(book, chapter, preview, false)
		if err != nil || len(data.Images) != 6 || data.Text != "开始\n\n结束" {
			t.Fatalf("bad data %v %+v", err, data)
		}
		for _, pic := range data.Images[1:] {
			if pic.Key != "" || pic.Source != "missing" {
				t.Fatal(pic)
			}
		}
		return data.Images[0]
	}
	pic := read(false)
	if strings.Join(resources, ",") != "/wrepub/test.png?a=1&b=2,/bad.png" || pic.Alt != "示例 & 图" || pic.Source != "remote" {
		t.Fatal(resources, pic)
	}
	if read(true).Key == pic.Key {
		t.Fatal("preview shared image")
	}
	book.Version++
	if read(false).Key == pic.Key {
		t.Fatal("new version shared image")
	}
	var partFiles []string
	filepath.WalkDir(dir, func(p string, e os.DirEntry, err error) error {
		if err == nil && !e.IsDir() && strings.HasSuffix(e.Name(), ".part") {
			partFiles = append(partFiles, p)
		}
		return nil
	})
	if len(partFiles) > 0 {
		t.Fatal(partFiles)
	}
}

// A PNG with a large, highly compressible ancillary chunk distinguishes
// streaming inflate from allocating the entire uncompressed entry.
func TestLargeEmbeddedPicture(t *testing.T) {
	var buf bytes.Buffer
	zipOut := zip.NewWriter(&buf)
	f, _ := zipOut.Create("Images/planet.png")
	png := demo.Planet()
	f.Write(png[:33])
	extra := make([]byte, 3<<20)
	copy(extra, "tEXtmetadata\x00")
	binary.Write(f, binary.BigEndian, uint32(len(extra)-4))
	f.Write(extra)
	binary.Write(f, binary.BigEndian, crc32.ChecksumIEEE(extra))
	f.Write(png[33:])
	f, _ = zipOut.Create("Text/second.xhtml")
	// Split the tag across both zlib's 2048-byte chunks and stored chunks.
	f.Write([]byte("<p>" + strings.Repeat("z", 2032) + "</p><img alt='a &amp; b' src='../Images/planet.png'/><p>好</p>"))
	zipOut.Close()
	c, err := wr.Open("", func(string, []byte) (int, []byte) { return 200, buf.Bytes() }, nil)
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	if err = c.DemoLogin(); err != nil {
		t.Fatal(err)
	}
	if err = c.SetCacheDir(t.TempDir()); err != nil {
		t.Fatal(err)
	}
	before := c.Metrics()
	data, err := c.Read(wr.Book{ID: "test", Version: 1, Format: "epub"}, wr.Chapter{UID: 3}, false, false)
	if err != nil || len(data.Images) != 1 || data.Images[0].Alt != "a & b" || data.Images[0].Offset != 2032 {
		t.Fatal(err, data.Images)
	}
	imageBytes, err := c.Image(data.Images[0].Key)
	if err != nil || len(imageBytes) != len(png)+len(extra)+8 {
		t.Fatal(err, len(imageBytes))
	}
	after := c.Metrics()
	t.Logf("archive %d B, image %d B, HAL peak %d B", buf.Len(), len(imageBytes), after.Peak)
	if after.Live != before.Live || after.Peak > 256*1024 {
		t.Fatal(before, after)
	}
}

func TestMalformedTarAndFallback(t *testing.T) {
	for _, mode := range []string{"checksum", "truncated", "status", "valid"} {
		t.Run(mode, func(t *testing.T) {
			requests := 0
			mock := func(target string, body []byte) (int, []byte) {
				u, _ := url.Parse(target)
				if u.Path == "/demo/ferry.tar" {
					status, data := demo.Request(target, body)
					switch mode {
					case "checksum":
						data[0] ^= 1
					case "truncated":
						data = data[:len(data)/2]
					case "status":
						status = 403
					}
					return status, data
				}
				if u.Path == "/wrepub/ferry.jpg" {
					requests++
					return 200, demo.Ferry()
				}
				return demo.Request(target, body)
			}
			dir := t.TempDir()
			c, err := wr.Open("", mock, nil)
			if err != nil {
				t.Fatal(err)
			}
			defer c.Close()
			if err = c.DemoLogin(); err != nil {
				t.Fatal(err)
			}
			if err = c.SetCacheDir(dir); err != nil {
				t.Fatal(err)
			}
			book := wr.Book{ID: "mist", Format: "epub"}
			ch := wr.Chapter{UID: 101, Tar: "https://res.weread.qq.com/demo/ferry.tar"}
			data, err := c.Read(book, ch, false, false)
			if err != nil || len(data.Images) != 1 {
				t.Fatal(err, data)
			}
			if mode == "valid" {
				if requests > 0 || data.Images[0].Source != "tar" {
					t.Fatal(requests, data.Images)
				}
			} else if requests != 1 || data.Images[0].Source != "remote" {
				t.Fatal(requests, data.Images)
			}
			var files []string
			filepath.WalkDir(dir, func(p string, e os.DirEntry, err error) error {
				if err == nil && !e.IsDir() {
					files = append(files, p)
				}
				return nil
			})
			if len(files) != 1 || filepath.Ext(files[0]) != ".img" {
				t.Fatal(files)
			}
		})
	}
}
