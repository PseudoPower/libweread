package server

import (
	"encoding/json"
	"net/url"
	"path/filepath"
	"strings"
	"testing"
	"unicode/utf8"

	wr "local/weread/backend/internal/weread"
)

func TestReadingElements(t *testing.T) {
	_, h := setup(t, true, nil)
	raw := check(t, h, "GET", "/api/books/mist/chapters/102", 200, "elements")
	var data wr.Content
	if err := json.Unmarshal([]byte(raw), &data); err != nil {
		t.Fatal(err)
	}
	if len(data.Images) != 2 || !strings.Contains(data.Source, "qqreader-footnote") {
		t.Fatal("expected two resources and intact source")
	}
	var types []string
	var text strings.Builder
	for _, e := range data.Elements {
		types = append(types, e.Type)
		if e.Offset < 0 || e.Offset+e.Length > len(data.Text) {
			t.Fatalf("invalid UTF-8 range %+v", e)
		}
		switch e.Type {
		case "text":
			part := data.Text[e.Offset : e.Offset+e.Length]
			if !utf8.ValidString(part) {
				t.Fatal("split character", part)
			}
			text.WriteString(part)
		case "heading":
			if e.Level != 2 {
				t.Fatal(e)
			}
		case "footnote":
			if e.ImageIndex != nil || e.Note != "这里的日期按农历计算。" || !strings.HasSuffix(data.Text[:e.Offset], "九月初七") {
				t.Fatal(e)
			}
		case "inlineImage", "image":
			if e.ImageIndex == nil || *e.ImageIndex >= len(data.Images) {
				t.Fatal(e)
			}
			img := data.Images[*e.ImageIndex]
			if img.Offset != e.Offset || img.Source != "embedded" || img.Key == "" {
				t.Fatal(e, img)
			}
			if e.Type == "inlineImage" && (*e.ImageIndex != 0 || e.Height != "1em" || img.Alt != "信封") {
				t.Fatal(e, img)
			}
			if e.Type == "image" && *e.ImageIndex != 1 {
				t.Fatal(e, img)
			}
		}
	}
	if got := strings.Join(types, " "); got != "heading text paragraphEnd paragraphBegin text footnote text inlineImage text paragraphEnd paragraphBegin text paragraphEnd image paragraphBegin text paragraphEnd paragraphBegin text lineBreak text paragraphEnd" {
		t.Fatal(got)
	}
	if text.String() != strings.ReplaceAll(data.Text, "\n", "") {
		t.Fatal("lost or repeated text")
	}
	status := check(t, h, "GET", "/api/status", 200, `"footnotes":1`)
	logs := check(t, h, "GET", "/api/debug/logs", 200, "wr_book_read_elements")
	if strings.Contains(status+logs, "按农历计算") {
		t.Fatal("footnote leaked into diagnostics")
	}
	for _, p := range []string{"/api/books/mist/chapters/102?preview=1", "/api/books/city/chapters/101"} {
		body := check(t, h, "GET", p, 200, "text")
		if strings.Contains(body, "footnote") || strings.Contains(body, "images") {
			t.Fatal("stale chapter data", body)
		}
	}
}

func TestNoteAndImageClasses(t *testing.T) {
	dir := t.TempDir()
	mock := func(target string, body []byte) (int, []byte) {
		u, _ := url.Parse(target)
		if u.Path != "/book/chapterdownload" {
			t.Errorf("unexpected resource request %s", u.Path)
			return 404, nil
		}
		if u.Query().Get("chapters") == "1" {
			return 200, testZip(`<head><img class="qqreader-footnote" alt="hidden"/></head>
<p>甲🙂<IMG alt="&lt;b&gt;&#x6CE8;&#37322;&lt;/b&gt; &amp; &quot;A&gt;B&quot;" class="other&#9;qqreader-footnote s-pic" src="https://res.weread.qq.com/wrepub/note.png"/>乙&#10;丙</p>`)
		}
		return 200, testZip(`<p>甲<img data-src="small.png" class="word s-pic" width="23" height="41" style="width: 1.25em; color:red; height: 1em"/>乙</p><img src="big.png" class="qqreader-footnote-ex s-picture"/>`)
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
	book := wr.Book{ID: "example", Version: 1, Format: "epub"}
	data, err := c.Read(book, wr.Chapter{UID: 1, Tar: "https://res.weread.qq.com/wrco/notes.tar"}, false, false)
	if err != nil || len(data.Images) != 0 || len(data.Elements) != 7 || data.Text != "甲🙂乙\n丙" {
		t.Fatalf("%v %+v", err, data)
	}
	note := data.Elements[2]
	if note.Type != "footnote" || note.Note != `<b>注释</b> & "A>B"` || note.Offset != len("甲🙂") || data.Elements[4].Type != "lineBreak" {
		t.Fatal(note)
	}
	data, err = c.Read(book, wr.Chapter{UID: 2}, false, false)
	if err != nil || len(data.Images) != 2 || len(data.Elements) != 6 {
		t.Fatalf("%v %+v", err, data)
	}
	glyph := data.Elements[2]
	if glyph.Type != "inlineImage" || glyph.Class != "word s-pic" || glyph.Width != "1.25em" || glyph.Height != "1em" || data.Elements[5].Type != "image" {
		t.Fatal(data.Elements)
	}
}

func TestNestedAssets(t *testing.T) {
	_, h := setup(t, true, nil)
	for _, p := range []string{"/reader/app.js", "/reader/downloads.js", "/reader/style.css", "/reader/content.js", "/shared/dom.js", "/debug/debug.js", "/debug/debug.css", "/assets/icon.svg", "/assets/landscape.svg", "/app.js"} {
		check(t, h, "GET", p, 200, "")
	}
	check(t, h, "GET", "/reader/", 404, "")
}
