package server

import (
	"archive/zip"
	"encoding/json"
	"io"
	"mime"
	"net/http"
	"os"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
	"time"

	wr "local/weread/backend/internal/weread"
)

type publication struct {
	Schema   int          `json:"schema"`
	Book     wr.Book      `json:"book"`
	Cover    string       `json:"cover"`
	Chapters []wr.Chapter `json:"chapters"`
}

func (p *publication) valid(b wr.Book) bool {
	if p.Schema != 1 || p.Book.ID != b.ID || p.Book.Version != b.Version || p.Book.Format != b.Format ||
		len(p.Chapters) == 0 || len(p.Chapters) != p.Book.ChapterSize || !validID.MatchString(b.ID) {
		return false
	}
	seen := make(map[int]bool, len(p.Chapters))
	for _, ch := range p.Chapters {
		if ch.UID < 0 || ch.UID > 1<<31-1 || seen[ch.UID] {
			return false
		}
		seen[ch.UID] = true
	}
	return true
}

// Only the desktop server needs to enumerate a directory at startup. Keep just
// the book headers here. The C reader streams the selected index on demand.
func (s *Server) discover() map[string]wr.Book {
	books := make(map[string]wr.Book)
	accountDir, err := s.client.AccountDir()
	if err != nil {
		return books
	}
	booksDir := filepath.Join(accountDir, "books")
	bookEntries, _ := os.ReadDir(booksDir)
	for _, be := range bookEntries {
		if !be.IsDir() {
			continue
		}
		verEntries, _ := os.ReadDir(filepath.Join(booksDir, be.Name()))
		for _, ve := range verEntries {
			if !ve.IsDir() || !strings.HasPrefix(ve.Name(), "v") {
				continue
			}
			vdir := filepath.Join(booksDir, be.Name(), ve.Name())
			files, _ := os.ReadDir(vdir)
			for _, file := range files {
				if !file.Type().IsRegular() {
					continue
				}
				name := file.Name()
				path := filepath.Join(vdir, name)
				if strings.HasPrefix(name, "offline.") && strings.HasSuffix(name, ".json") {
					if p, err := s.loadCatalog(path); err == nil {
						b := p.Book
						b.Local = false
						if old, ok := books[b.ID]; !ok || b.Version > old.Version {
							books[b.ID] = b
						}
					}
					continue
				}
				if name != "book.epub" {
					continue
				}
				z, err := zip.OpenReader(path)
				if err != nil {
					continue
				}
				for _, f := range z.File {
					if f.Name != "META-INF/weread.json" || f.Method != zip.Store || f.UncompressedSize64 > 16<<20 {
						continue
					}
					r, err := f.Open()
					if err != nil {
						break
					}
					var p publication
					err = json.NewDecoder(io.LimitReader(r, 16<<20)).Decode(&p)
					r.Close()
					if err != nil || !p.valid(p.Book) {
						break
					}
					actual, err := s.client.EPUBPath(p.Book)
					if err == nil && actual == path {
						p.Book.Local = true
						if old, ok := books[p.Book.ID]; !ok || p.Book.Version >= old.Version {
							books[p.Book.ID] = p.Book
						}
					}
					break
				}
				z.Close()
			}
		}
	}
	return books
}

// A cached shelf can outlive network availability. Never reuse another version.
func savedShelf(books []wr.Book, saved map[string]wr.Book, refresh bool) []wr.Book {
	for i, b := range books {
		if local, ok := saved[b.ID]; ok {
			// A version retry can advance the active book beyond an older
			// shelf snapshot. Explicit synchronization remains authoritative.
			if !refresh && local.Version > b.Version && local.Format == b.Format {
				books[i].Version = local.Version
				books[i].ChapterSize = local.ChapterSize
			}
			books[i].Local = local.Local && local.Version == books[i].Version && local.Format == b.Format
			delete(saved, b.ID)
		}
	}
	var extra []wr.Book
	for _, b := range saved {
		extra = append(extra, b)
	}
	sort.Slice(extra, func(i, j int) bool { return extra[i].Title < extra[j].Title })
	return append(books, extra...)
}

func (s *Server) localIndex(b wr.Book) (*publication, error) {
	if p := s.local[b.ID]; p != nil && p.Book.Version == b.Version {
		return p, nil
	}
	data, err := s.client.EPUBBytes(b, "")
	if err != nil {
		return nil, err
	}
	var p publication
	if json.Unmarshal(data, &p) != nil || !p.valid(b) {
		return nil, problem("WR_ERR_ARCHIVE", "本地 EPUB 目录损坏")
	}
	s.local[b.ID] = &p
	return &p, nil
}

func (s *Server) bookCatalog(b *wr.Book, refresh bool) (*catalog, error) {
	if b.Local && !refresh {
		if p, err := s.localIndex(*b); err == nil {
			return &catalog{Chapters: p.Chapters}, nil
		}
		b.Local = false
	}
	if !refresh && s.catalogs[b.ID] == nil {
		if p := s.planFor(*b); p != nil {
			return &catalog{Chapters: p.Chapters}, nil
		}
	}
	return s.catalog(b.ID, refresh)
}

func (s *Server) buildEPUB(j *job, d *download) (err error) {
	started := time.Now()
	defer func() { s.operation("wr_epub_download", started, err) }()
	book, err := s.findBook(j.id)
	if err != nil {
		return err
	}
	b := *book
	d.Title = b.Title
	d.Version = b.Version
	if b.Format != "epub" && b.Format != "txt" {
		return problem("FORMAT", "仅支持 EPUB 和 TXT")
	}
	list, err := s.catalog(b.ID, false)
	if err != nil {
		return err
	}
	d.Total = len(list.Chapters)
	s.publish(*d)
	if d.Total == 0 || b.ChapterSize > d.Total {
		return problem("INCOMPLETE", "目录不完整，请刷新目录后重试")
	}
	if j.ctx.Err() != nil {
		return j.ctx.Err()
	}
	writer, err := s.client.BeginEPUB(b, d.Total)
	if err != nil {
		return err
	}
	defer writer.Abort()
	for i, ch := range list.Chapters {
		if i > 0 {
			s.yieldDownload(j, 0)
		}
		if j.ctx.Err() != nil {
			return j.ctx.Err()
		}
		if !s.snapshot().LoggedIn {
			return problem("SIGNED_OUT", "会话已过期")
		}
		start := time.Now()
		err = writer.Add(ch)
		s.operation("wr_epub_add", start, err)
		if err != nil {
			return err
		}
		d.Done++
		s.publish(*d)
	}
	if j.ctx.Err() != nil {
		return j.ctx.Err()
	}
	if s.shelf != nil {
		for _, cur := range s.shelf.Books {
			if cur.ID == b.ID && cur.Version != b.Version {
				return problem("WR_ERR_BOOK_VERSION", "书籍版本已更新")
			}
		}
	}
	if err = writer.Finish(); err != nil {
		return err
	}
	delete(s.local, b.ID)
	if _, err = s.localIndex(b); err != nil {
		return err
	}
	path, err := s.client.EPUBPath(b)
	if err != nil {
		return err
	}
	info, err := os.Stat(path)
	if err != nil {
		return err
	}
	d.Bytes = info.Size()
	if s.shelf != nil {
		for i, cur := range s.shelf.Books {
			if cur.ID == b.ID && cur.Version == b.Version {
				s.shelf.Books[i].Local = true
			}
		}
	}
	return nil
}

type attachment struct {
	f     *os.File
	title string
}

func (s *Server) epubRoutes(m *http.ServeMux) {
	m.HandleFunc("POST /api/books/{id}/epub", func(w http.ResponseWriter, r *http.Request) {
		if !s.snapshot().LoggedIn {
			reply(w, nil, problem("WR_ERR_NOT_LOGGED_IN", "请先登录"))
			return
		}
		d, err := s.startDownload(r.PathValue("id"), "epub", nil)
		reply(w, d, err)
	})
	m.HandleFunc("DELETE /api/books/{id}/epub/task", func(w http.ResponseWriter, r *http.Request) {
		if s.stopDownload(r.PathValue("id"), "epub") == nil {
			reply(w, nil, problem("NO_TASK", "没有正在进行的下载"))
			return
		}
		reply(w, map[string]bool{"ok": true}, nil)
	})
	m.HandleFunc("GET /api/books/{id}/epub", s.serial(func(r *http.Request) (any, error) {
		b, err := s.findBook(r.PathValue("id"))
		if err != nil {
			return nil, err
		}
		if !b.Local {
			return nil, problem("BOOK_NOT_FOUND", "本地没有此版本的 EPUB")
		}
		path, err := s.client.EPUBPath(*b)
		if err != nil {
			return nil, err
		}
		f, err := os.Open(path)
		if err != nil {
			return nil, problem("BOOK_NOT_FOUND", "本地文件不可用")
		}
		return attachment{f, b.Title}, nil
	}))
	m.HandleFunc("GET /api/books/{id}/epub/images/{key}", s.serial(func(r *http.Request) (any, error) {
		b, err := s.findBook(r.PathValue("id"))
		if err != nil {
			return nil, err
		}
		if b.Local {
			data, err := s.client.EPUBBytes(*b, r.PathValue("key"))
			if err == nil {
				return imageData(data), nil
			}
		}
		return nil, problem("IMAGE_NOT_FOUND", "本地插图不可用")
	}))
}

func (a attachment) send(w http.ResponseWriter) {
	defer a.f.Close()
	name := strings.Map(func(r rune) rune {
		if r < 32 || r == '/' || r == '\\' {
			return '_'
		}
		return r
	}, a.title)
	w.Header().Set("Content-Disposition", mime.FormatMediaType("attachment", map[string]string{"filename": name + ".epub"}))
	if info, err := a.f.Stat(); err == nil {
		w.Header().Set("Content-Length", strconv.FormatInt(info.Size(), 10))
	}
	w.Header().Set("Content-Type", "application/epub+zip")
	_, _ = io.Copy(w, a.f)
}
