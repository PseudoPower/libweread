package weread

/*
#include "bridge.h"
*/
import "C"

import (
	"errors"
	"unsafe"
)

type Writer struct {
	client *Client
	ptr    *C.wr_epub_writer_t
}

func field(dst []C.char, s string) bool {
	if len(s) >= len(dst) {
		return false
	}
	for i := 0; i < len(s); i++ {
		dst[i] = C.char(s[i])
	}
	return true
}

func nativeBook(b Book) (*C.wr_book_t, error) {
	n := &C.wr_book_t{version: C.int32_t(b.Version), format: C.WR_FORMAT_EPUB}
	if b.Format == "txt" {
		n.format = C.WR_FORMAT_TXT
	}
	if !field(n.book_id[:], b.ID) || !field(n.cover[:], b.Cover) || !field(n.author[:], b.Author) || !field(n.title[:], b.Title) {
		return nil, errors.New("invalid EPUB metadata")
	}
	return n, nil
}

func (c *Client) EPUBPath(b Book) (string, error) {
	n, err := nativeBook(b)
	if err != nil {
		return "", err
	}
	var path [640]C.char
	if err = c.check(C.wr_epub_path(c.b.client, n, &path[0], C.size_t(len(path)))); err != nil {
		return "", err
	}
	return C.GoString(&path[0]), nil
}

func (c *Client) AccountDir() (string, error) {
	var path [640]C.char
	if err := c.check(C.wr_store_account_dir(c.b.client, &path[0], C.size_t(len(path)))); err != nil {
		return "", err
	}
	return C.GoString(&path[0]), nil
}

func (c *Client) MigrateV2() error {
	return c.check(C.wr_store_migrate_v2(c.b.client))
}

func (c *Client) BeginEPUB(b Book, count int) (*Writer, error) {
	n, err := nativeBook(b)
	if err != nil {
		return nil, err
	}
	var p *C.wr_epub_writer_t
	if err = c.check(C.wr_epub_begin(c.b.client, n, C.size_t(count), &p)); err != nil {
		return nil, err
	}
	return &Writer{c, p}, nil
}

func nativeChapter(ch Chapter) (*C.wr_chapter_t, error) {
	n := C.wr_chapter_t{chapter_uid: C.int32_t(ch.UID), chapter_idx: C.int32_t(ch.Index), level: C.int32_t(ch.Level), word_count: C.int32_t(ch.WordCount)}
	if !field(n.title[:], ch.Title) || !field(n.tar[:], ch.Tar) {
		return nil, errors.New("invalid chapter metadata")
	}
	return &n, nil
}

func (w *Writer) Add(ch Chapter) error {
	n, err := nativeChapter(ch)
	if err != nil {
		return err
	}
	return w.client.check(C.wr_epub_add(w.ptr, n))
}

func (c *Client) CacheChapter(b Book, ch Chapter) error {
	book, err := nativeBook(b)
	if err != nil {
		return err
	}
	n, err := nativeChapter(ch)
	if err != nil {
		return err
	}
	return c.check(C.wr_offline_save(c.b.client, book, n))
}

type Fingerprint struct {
	Bytes uint32 `json:"bytes"`
	CRC32 uint32 `json:"crc32"`
}

func (c *Client) CachedStat(b Book, uid int) (Fingerprint, error) {
	book, err := nativeBook(b)
	if err != nil {
		return Fingerprint{}, err
	}
	var size, crc C.uint32_t
	err = c.check(C.wr_offline_stat(c.b.client, book, C.int32_t(uid), &size, &crc))
	return Fingerprint{uint32(size), uint32(crc)}, err
}

func (w *Writer) Finish() error {
	p := w.ptr
	w.ptr = nil
	return w.client.check(C.wr_epub_finish(p))
}

func (w *Writer) Abort() {
	C.wr_epub_abort(w.ptr)
	w.ptr = nil
}

func (c *Client) EPUBBytes(b Book, image string) ([]byte, error) {
	return c.localBytes(b, -1, image)
}

func (c *Client) CachedImage(b Book, uid int, image string) ([]byte, error) {
	if uid < 0 || uid > 1<<31-1 || image == "" {
		return nil, errors.New("invalid image")
	}
	return c.localBytes(b, uid, image)
}

func (c *Client) localBytes(b Book, uid int, image string) ([]byte, error) {
	n, err := nativeBook(b)
	if err != nil {
		return nil, err
	}
	var key *C.char
	if image != "" {
		key = C.CString(image)
		defer C.free(unsafe.Pointer(key))
	}
	var out C.buffer
	err = c.check(C.bridge_local_bytes(c.b, n, C.int(uid), key, &out))
	defer C.free(unsafe.Pointer(out.data))
	if err != nil {
		return nil, err
	}
	return C.GoBytes(unsafe.Pointer(out.data), C.int(out.len)), nil
}

// OfflineMetadata allows any cached snapshot, with no network fallback.
func (c *Client) OfflineMetadata() {
	C.wr_client_set_metadata_max_age(c.b.client, ^C.uint32_t(0))
}
