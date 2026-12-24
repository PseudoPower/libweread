// Package weread owns the native client. Callers serialize all operations except Cancel.
package weread

/*
#cgo CFLAGS: -I${SRCDIR}/../../../libweread/include -I${SRCDIR}/../../../libweread/ports/posix -Wall -Wextra
#cgo LDFLAGS: -L${SRCDIR}/../../../libweread/build -lweread_posix -lweread -lcurl -lz
#include "bridge.h"
*/
import "C"

import (
	"fmt"
	"net/url"
	"runtime/cgo"
	"strings"
	"unsafe"
)

type Book struct {
	Local          bool   `json:"local,omitempty"`
	Cover          string `json:"-"`
	HasCover       bool   `json:"hasCover,omitempty"`
	ID             string `json:"id"`
	Title          string `json:"title"`
	Author         string `json:"author"`
	Format         string `json:"format"`
	Version        int    `json:"version"`
	ChapterSize    int    `json:"chapterSize"`
	Soldout        int    `json:"soldout"`
	Progress       int    `json:"progress"`
	ProgressUID    int    `json:"progressUid"`
	ProgressIndex  int    `json:"progressIndex"`
	ProgressOffset int    `json:"progressOffset"`
	Updated        int64  `json:"updated"`
}

type Chapter struct {
	Tar       string `json:"-"`
	HasTar    bool   `json:"hasTar,omitempty"`
	UID       int    `json:"uid"`
	Index     int    `json:"index"`
	Level     int    `json:"level"`
	WordCount int    `json:"wordCount"`
	Paid      bool   `json:"paid"`
	Title     string `json:"title"`
}

type Image struct {
	Offset int    `json:"offset"` // UTF-8 bytes in Text, not JavaScript code units
	Key    string `json:"key,omitempty"`
	Alt    string `json:"alt,omitempty"`
	Source string `json:"source"`
}

type Element struct {
	Type       string `json:"type"`
	Offset     int    `json:"offset"`
	Length     int    `json:"length,omitempty"`
	Level      int    `json:"level,omitempty"`
	ImageIndex *int   `json:"imageIndex,omitempty"`
	Note       string `json:"note,omitempty"`
	Class      string `json:"class,omitempty"`
	Width      string `json:"width,omitempty"`
	Height     string `json:"height,omitempty"`
}

type Content struct {
	Origin   string    `json:"origin"`
	Local    bool      `json:"local,omitempty"`
	Elements []Element `json:"elements,omitempty"`
	Images   []Image   `json:"images,omitempty"`
	Text     string    `json:"text"`
	Source   string    `json:"source,omitempty"`
}

type Metrics struct {
	Live        uint64 `json:"live"`
	Peak        uint64 `json:"peak"`
	Allocations uint64 `json:"allocations"`
}

type Trace struct {
	RedirectHost string  `json:"redirectHost,omitempty"`
	Method       string  `json:"method"`
	Path         string  `json:"path"`
	Status       int     `json:"status"`
	Code         int     `json:"code"`
	Bytes        int     `json:"bytes"`
	Duration     float64 `json:"durationMs"`
}

type Failure struct {
	Code       int    `json:"code"`
	Name       string `json:"name"`
	Message    string `json:"message"`
	HTTPStatus int    `json:"httpStatus,omitempty"`
	ServerCode int    `json:"serverErrorCode,omitempty"`
	Version    int    `json:"newBookVersion,omitempty"`
}

func (e *Failure) Error() string { return e.Name + " " + e.Message }

var reasons = [...]string{"OK", "INVALID_ARG", "NOMEM", "HTTP", "JSON", "CRYPTO", "ARCHIVE", "STORAGE",
	"NOT_LOGGED_IN", "AUTH_EXPIRED", "CAPTCHA_REQUIRED", "NEED_PAY", "BOOK_VERSION", "BOOK_SOLDOUT", "SERVER", "ABORTED"}

type Mock func(url string, body []byte) (int, []byte)

type Client struct {
	b        *C.bridge
	handle   cgo.Handle
	trace    func(Trace)
	mock     Mock
	books    []Book
	chapters []Chapter
	images   []Image
	elements []Element
}

func Open(path string, mock Mock, trace func(Trace)) (*Client, error) {
	if len(path) >= 512 {
		return nil, fmt.Errorf("session path too long")
	}
	c := &Client{trace: trace, mock: mock}
	c.handle = cgo.NewHandle(c)
	p := C.CString(path)
	defer C.free(unsafe.Pointer(p))
	c.b = C.bridge_open(p, C.uintptr_t(c.handle), C.bool(mock != nil))
	if c.b == nil {
		c.handle.Delete()
		return nil, fmt.Errorf("cannot create libweread client")
	}
	return c, nil
}

func (c *Client) Close() { C.bridge_close(c.b); c.handle.Delete() }

func (c *Client) Cancel(v bool) { C.wr_hal_posix_set_cancelled(c.b.posix, C.bool(v)) }

func (c *Client) Metrics() Metrics {
	return Metrics{uint64(c.b.live), uint64(c.b.peak), uint64(c.b.allocations)}
}

func (c *Client) Session() (bool, string) {
	var s C.wr_session_t
	C.wr_client_get_session(c.b.client, &s)
	return bool(C.wr_client_is_logged_in(c.b.client)), C.GoString(&s.user_name[0])
}

func (c *Client) DemoLogin() error { return c.check(C.bridge_demo_session(c.b)) }

func (c *Client) Logout() { C.wr_client_logout_local(c.b.client) }

func (c *Client) StartQR() ([]byte, error) {
	err := c.check(C.wr_auth_start_qr(c.b.client, &c.b.qr))
	if err != nil {
		return nil, err
	}
	return C.GoBytes(unsafe.Pointer(c.b.qr.qr_image), C.int(c.b.qr.qr_image_len)), nil
}

func (c *Client) FreeQR() { C.wr_qr_session_free(c.b.client, &c.b.qr) }

func (c *Client) Poll() (string, error) {
	var st C.wr_qr_status_t
	if err := c.check(C.bridge_poll(c.b, &st)); err != nil {
		return "error", err
	}
	switch st {
	case C.WR_QR_WAITING:
		return "waiting", nil
	case C.WR_QR_SCANNED:
		return "scanned", nil
	case C.WR_QR_CONFIRMED:
		return "confirmed", nil
	case C.WR_QR_TIMEOUT:
		return "expired", nil
	case C.WR_QR_CANCELED:
		return "canceled", nil
	default:
		return "error", &Failure{Name: "QR_ERROR", Message: "扫码状态异常", ServerCode: int(c.b.qr.last_errcode)}
	}
}

func (c *Client) Login() error { return c.check(C.bridge_login(c.b)) }

func (c *Client) check(rc C.wr_err_t) error {
	if rc == C.WR_OK {
		return nil
	}
	var d C.wr_error_detail_t
	C.wr_client_last_error(c.b.client, &d)
	name := "UNKNOWN"
	if i := -int(rc); i > 0 && i < len(reasons) {
		name = reasons[i]
	}
	// Upstream free-form messages may include credentials. Expose only local descriptions.
	return &Failure{int(rc), "WR_ERR_" + name, C.GoString(C.wr_err_str(rc)), int(d.http_status), int(d.server_errcode), int(d.new_book_version)}
}

func (c *Client) Shelf(full bool) ([]Book, int64, error) {
	c.books = []Book{}
	defer func() { c.books = nil }()
	var key C.int64_t
	err := c.check(C.bridge_shelf(c.b, C.bool(full), &key))
	return c.books, int64(key), err
}

func (c *Client) Catalog(id string) ([]Chapter, int64, error) {
	c.chapters = []Chapter{}
	defer func() { c.chapters = nil }()
	var key C.int64_t
	p := C.CString(id)
	defer C.free(unsafe.Pointer(p))
	err := c.check(C.bridge_catalog(c.b, p, &key))
	return c.chapters, int64(key), err
}

func (c *Client) SetCacheDir(dir string) error {
	p := C.CString(dir)
	defer C.free(unsafe.Pointer(p))
	return c.check(C.wr_client_set_cache_dir(c.b.client, p))
}

func (c *Client) SetMetadataPolicy(refresh bool) {
	var age C.uint32_t = 5 * 60 * 1000
	if refresh {
		age = 0
	}
	C.wr_client_set_metadata_max_age(c.b.client, age)
}

func (c *Client) Image(key string) ([]byte, error) {
	p := C.CString(key)
	defer C.free(unsafe.Pointer(p))
	var out C.buffer
	err := c.check(C.bridge_image(c.b, p, &out))
	defer C.free(unsafe.Pointer(out.data))
	if err != nil {
		return nil, err
	}
	return C.GoBytes(unsafe.Pointer(out.data), C.int(out.len)), nil
}

func (c *Client) Cover(b Book) ([]byte, error) {
	p, u := C.CString(b.ID), C.CString(b.Cover)
	defer C.free(unsafe.Pointer(p))
	defer C.free(unsafe.Pointer(u))
	var out C.buffer
	err := c.check(C.bridge_cover(c.b, p, C.int(b.Version), u, &out))
	defer C.free(unsafe.Pointer(out.data))
	if err != nil {
		return nil, err
	}
	return C.GoBytes(unsafe.Pointer(out.data), C.int(out.len)), nil
}

func (c *Client) Read(b Book, chapter Chapter, preview, meta bool) (Content, error) {
	return c.read(b, chapter, preview, meta, 0)
}

func (c *Client) ReadEPUB(b Book, chapter Chapter) (Content, error) {
	return c.read(b, chapter, false, false, C.WR_IMAGE_EPUB)
}

func (c *Client) ReadCached(b Book, chapter Chapter) (Content, error) {
	return c.read(b, chapter, false, false, C.WR_IMAGE_OFFLINE)
}

// The server changes the network gate under the same lock as native calls.
func (c *Client) SetNetworkOff(off bool) {
	c.b.network_off = C.bool(off)
}

func (c *Client) read(b Book, chapter Chapter, preview, meta bool, source C.int) (Content, error) {
	if b.Format != "epub" && b.Format != "txt" {
		return Content{}, &Failure{Name: "FORMAT", Message: "阅读器仅支持 EPUB 和 TXT"}
	}
	p := C.CString(b.ID)
	defer C.free(unsafe.Pointer(p))
	tar := C.CString(chapter.Tar)
	defer C.free(unsafe.Pointer(tar))
	defer func() { c.images = nil; c.elements = nil }()
	var raw, text C.buffer
	err := c.check(C.bridge_read(c.b, p, C.int(b.Version), C.bool(b.Format == "txt"), C.int(chapter.UID), C.bool(preview), C.bool(meta), source, tar, &raw, &text))
	defer C.free(unsafe.Pointer(raw.data))
	defer C.free(unsafe.Pointer(text.data))
	if err != nil {
		return Content{}, err
	}
	data := C.GoStringN(raw.data, C.int(raw.len))
	origin := "online"
	switch source {
	case C.WR_IMAGE_EPUB:
		origin = "epub"
	case C.WR_IMAGE_OFFLINE:
		origin = "cache"
	}
	if b.Format == "txt" && source == 0 {
		return Content{Origin: origin, Text: data}, nil
	}
	return Content{Origin: origin, Local: source == C.WR_IMAGE_EPUB, Text: C.GoStringN(text.data, C.int(text.len)), Source: data, Images: c.images, Elements: c.elements}, nil
}

func client(h C.uintptr_t) *Client { return cgo.Handle(h).Value().(*Client) }

//export goBook
func goBook(h C.uintptr_t, b *C.wr_book_t) {
	c := client(h)
	c.books = append(c.books, Book{
		Cover: C.GoString(&b.cover[0]), HasCover: b.cover[0] != 0,
		ID: C.GoString(&b.book_id[0]), Title: C.GoString(&b.title[0]), Author: C.GoString(&b.author[0]),
		Format: strings.ToLower(C.GoString(&b.format_str[0])), Version: int(b.version), ChapterSize: int(b.chapter_size),
		Soldout: int(b.soldout), Progress: int(b.progress_percent), ProgressUID: int(b.progress_chapter_uid),
		ProgressIndex: int(b.progress_chapter_idx), ProgressOffset: int(b.progress_chapter_offset), Updated: int64(b.read_update_time),
	})
}

//export goChapter
func goChapter(h C.uintptr_t, v *C.wr_chapter_t) {
	c := client(h)
	c.chapters = append(c.chapters, Chapter{UID: int(v.chapter_uid), Index: int(v.chapter_idx), Level: int(v.level), WordCount: int(v.word_count), Paid: bool(v.paid), Title: C.GoString(&v.title[0]), Tar: C.GoString(&v.tar[0]), HasTar: v.tar[0] != 0})
}

var elementNames = [...]string{
	C.WR_ELEMENT_PARAGRAPH_BEGIN: "paragraphBegin",
	C.WR_ELEMENT_PARAGRAPH_END:   "paragraphEnd",
	C.WR_ELEMENT_TEXT:            "text",
	C.WR_ELEMENT_HEADING:         "heading",
	C.WR_ELEMENT_LINE_BREAK:      "lineBreak",
	C.WR_ELEMENT_IMAGE:           "image",
	C.WR_ELEMENT_INLINE_IMAGE:    "inlineImage",
	C.WR_ELEMENT_FOOTNOTE:        "footnote",
}

//export goElement
func goElement(h C.uintptr_t, v *C.wr_element_t) C.bool {
	c := client(h)
	// Bound the event stream independently of the chapter's byte limit.
	if len(c.elements) >= 1<<16 || int(v._type) >= len(elementNames) {
		return false
	}
	e := Element{Type: elementNames[v._type], Offset: int(v.offset), Length: int(v.length), Level: int(v.level),
		Note: C.GoString(v.note), Class: C.GoString(v.class_name), Width: C.GoString(v.width), Height: C.GoString(v.height)}
	if v._type == C.WR_ELEMENT_IMAGE || v._type == C.WR_ELEMENT_INLINE_IMAGE {
		index := int(v.image_index)
		e.ImageIndex = &index
	}
	c.elements = append(c.elements, e)
	return true
}

//export goImage
func goImage(h C.uintptr_t, v *C.wr_image_ref_t) {
	c := client(h)
	sources := [...]string{"missing", "cache", "embedded", "tar", "remote", "epub", "offline"}
	c.images = append(c.images, Image{Offset: int(v.text_offset), Key: C.GoString(&v.key[0]), Alt: C.GoString(v.alt), Source: sources[v.source]})
}

//export goMock
func goMock(h C.uintptr_t, target, body *C.char, n C.size_t, out *C.buffer) C.int {
	status, reply := client(h).mock(C.GoString(target), C.GoBytes(unsafe.Pointer(body), C.int(n)))
	out.data = (*C.char)(C.CBytes(reply))
	out.len = C.size_t(len(reply))
	return C.int(status)
}

//export goTrace
func goTrace(h C.uintptr_t, target, redirect *C.char, method C.wr_http_method_t, status C.int, rc C.wr_err_t, n C.size_t, us C.int64_t) {
	c := client(h)
	if c.trace == nil {
		return
	}
	t := Trace{Method: "GET", Status: int(status), Code: int(rc), Bytes: int(n), Duration: float64(us) / 1000}
	if method == C.WR_HTTP_POST {
		t.Method = "POST"
	}
	if u, err := url.Parse(C.GoString(target)); err == nil {
		t.Path = u.Path
	}
	if location, err := url.Parse(C.GoString(redirect)); err == nil && t.Path == "/resource" {
		t.RedirectHost = location.Hostname()
	}
	c.trace(t)
}
