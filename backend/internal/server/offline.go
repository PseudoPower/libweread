package server

import (
	"encoding/json"
	"errors"
	"net/http"
	"os"
	"strconv"
	"time"

	wr "local/weread/backend/internal/weread"
)

func (s *Server) readCached(p *offlinePlan, b wr.Book, ch wr.Chapter) (wr.Content, error) {
	uid := ch.UID
	stat, err := s.client.CachedStat(b, uid)
	if err == nil && stat == p.Records[uid] {
		data, err := s.client.ReadCached(b, ch)
		if err == nil {
			return data, nil
		}
		if failureOf(err).Name == "WR_ERR_NOMEM" {
			return wr.Content{}, err
		}
	} else if err != nil && failureOf(err).Name == "WR_ERR_NOMEM" {
		return wr.Content{}, err
	}
	bad := problem("CACHE_CORRUPT", "本章缓存缺失或损坏，请恢复联网后重新缓存")
	if err := p.record(receipt{UID: uid, Error: failureOf(bad)}); err != nil {
		return wr.Content{}, err
	}
	return wr.Content{}, bad
}

func (s *Server) prepareCache(j *job, b wr.Book, list *catalog) (*offlinePlan, error) {
	path, err := s.planPath(b)
	if err != nil {
		return nil, err
	}
	if len(list.Chapters) < b.ChapterSize {
		return nil, problem("INCOMPLETE", "目录不完整，请刷新目录后重试")
	}
	b.Local = false
	b.ChapterSize = len(list.Chapters)
	p := &offlinePlan{publication: publication{Schema: 1, Book: b, Chapters: list.Chapters}, path: path, Records: make(map[int]wr.Fingerprint)}
	if !p.valid(b) {
		return nil, problem("INCOMPLETE", "目录为空或存在重复章节")
	}
	// Re-open the journal when resuming. An unreadable file must not be
	// mistaken for an empty task and overwritten with zero progress.
	old, err := s.loadPlan(path)
	if err != nil && !errors.Is(err, os.ErrNotExist) {
		if failureOf(err).Name != "CACHE_CORRUPT" {
			return nil, storageError()
		}
		// A malformed manifest cannot establish which files match the book.
		// Discard its receipts and rebuild from the validated current catalog.
		old = nil
	}
	if old != nil {
		for _, ch := range list.Chapters {
			if j.ctx.Err() != nil {
				return nil, j.ctx.Err()
			}
			if want, ok := old.Records[ch.UID]; ok {
				if j.only != nil && *j.only != ch.UID {
					p.Records[ch.UID] = want
					continue
				}
				got, err := s.client.CachedStat(b, ch.UID)
				if err != nil && failureOf(err).Name == "WR_ERR_NOMEM" {
					return nil, err
				}
				if err == nil && got == want {
					p.Records[ch.UID] = got
				}
			}
		}
	}
	if err = writeJSON(path, false, func(enc *json.Encoder) error { return enc.Encode(p.publication) }); err != nil {
		return nil, err
	}
	if err = writeJSON(path+"l", false, func(enc *json.Encoder) error {
		for _, ch := range p.Chapters {
			if r, ok := p.Records[ch.UID]; ok {
				if err := enc.Encode(receipt{UID: ch.UID, Fingerprint: r}); err != nil {
					return err
				}
			}
		}
		return nil
	}); err != nil {
		return nil, err
	}
	s.plan = p
	return p, nil
}

func (s *Server) buildCache(j *job, d *download) (err error) {
	started := time.Now()
	defer func() { s.operation("wr_offline_download", started, err) }()
	book, err := s.findBook(j.id)
	if err != nil {
		return err
	}
	b := *book
	d.Title, d.Version = b.Title, b.Version
	list, err := s.catalog(j.id, false)
	if err != nil {
		return err
	}
	if j.only != nil {
		if _, ok := list.chapter(*j.only); !ok {
			return problem("CHAPTER_NOT_FOUND", "章节不在目录中")
		}
	}
	p, err := s.prepareCache(j, b, list)
	if err != nil {
		return err
	}
	*d, _ = p.snapshot()
	d.State = "running"
	s.publish(*d)
	for _, ch := range list.Chapters {
		if j.only != nil && *j.only != ch.UID {
			continue
		}
		if _, ok := p.Records[ch.UID]; ok {
			continue
		}
		d.UID = ch.UID
		for attempt := 0; ; attempt++ {
			if j.ctx.Err() != nil {
				return j.ctx.Err()
			}
			if !s.snapshot().LoggedIn {
				return problem("SIGNED_OUT", "会话已过期")
			}
			cur, e := s.findBook(b.ID)
			if e != nil {
				return e
			}
			if cur.Version != b.Version || cur.Format != b.Format {
				return problem("WR_ERR_BOOK_VERSION", "书籍版本已更新")
			}
			start := time.Now()
			err = s.client.CacheChapter(b, ch)
			s.operation("wr_offline_save", start, err)
			if err == nil {
				break
			}
			if j.ctx.Err() != nil {
				return j.ctx.Err()
			}
			f := failureOf(err)
			if attempt >= 2 || (f.Name != "WR_ERR_HTTP" && !(f.Name == "WR_ERR_SERVER" && f.HTTPStatus >= 500)) {
				if e := p.record(receipt{UID: ch.UID, Error: f}); e != nil {
					return e
				}
				s.plan = p
				return err
			}
			s.yieldDownload(j, time.Duration(1<<attempt)*300*time.Millisecond)
		}
		stat, err := s.client.CachedStat(b, ch.UID)
		if err != nil {
			return err
		}
		if err = p.record(receipt{UID: ch.UID, Fingerprint: stat}); err != nil {
			return err
		}
		s.plan = p
		d.Bytes += int64(stat.Bytes)
		d.Done++
		s.publish(*d)
		if j.only == nil && d.Done < d.Total {
			// Local fixtures otherwise finish before a human can press Pause.
			var delay time.Duration
			if s.snapshot().Mode == "demo" {
				delay = 1200 * time.Millisecond
			}
			s.yieldDownload(j, delay)
		}
	}
	return nil
}

func networkOff() error { return problem("NETWORK_OFF", "当前模拟断网，请先恢复联网") }

func (s *Server) offlineRoutes(m *http.ServeMux) {
	m.HandleFunc("POST /api/debug/network", s.serial(func(r *http.Request) (any, error) {
		v := r.URL.Query().Get("offline")
		if v != "1" && v != "0" {
			return nil, problem("INVALID_ID", "需指定 offline=0 或 1")
		}
		off := v == "1"
		if off {
			s.stopDownload("", "")
		}
		s.client.SetNetworkOff(off)
		s.mu.Lock()
		s.state.NetworkOff = off
		s.signal()
		s.mu.Unlock()
		return s.snapshot(), nil
	}))
	m.HandleFunc("POST /api/books/{id}/offline", func(w http.ResponseWriter, r *http.Request) {
		if !s.snapshot().LoggedIn {
			reply(w, nil, problem("WR_ERR_NOT_LOGGED_IN", "请先登录"))
			return
		}
		var only *int
		if q := r.URL.Query(); q.Has("uid") {
			v, err := strconv.ParseInt(q.Get("uid"), 10, 32)
			if err != nil || v < 0 {
				reply(w, nil, problem("INVALID_ID", "无效的章节 ID"))
				return
			}
			uid := int(v)
			only = &uid
		}
		d, err := s.startDownload(r.PathValue("id"), "cache", only)
		reply(w, d, err)
	})
	m.HandleFunc("DELETE /api/books/{id}/offline/task", func(w http.ResponseWriter, r *http.Request) {
		if s.stopDownload(r.PathValue("id"), "cache") == nil {
			reply(w, nil, problem("NO_TASK", "没有正在缓存的任务"))
			return
		}
		reply(w, map[string]bool{"ok": true}, nil)
	})
	m.HandleFunc("GET /api/books/{id}/offline", s.serial(func(r *http.Request) (any, error) {
		b, err := s.findBook(r.PathValue("id"))
		if err != nil {
			return nil, err
		}
		d := download{Kind: "cache", BookID: b.ID, Version: b.Version, State: "idle", Total: b.ChapterSize}
		uids := []int{}
		if p := s.planFor(*b); p != nil {
			d, uids = p.snapshot()
		}
		if j := s.snapshot().Download; j != nil && j.Kind == "cache" && j.BookID == b.ID && j.State == "running" {
			d = *j
		}
		return struct {
			download
			UIDs []int `json:"uids"`
		}{d, uids}, nil
	}))
	m.HandleFunc("GET /api/books/{id}/offline/{uid}/images/{key}", s.serial(func(r *http.Request) (any, error) {
		uid, err := strconv.ParseInt(r.PathValue("uid"), 10, 32)
		if err != nil || uid < 0 {
			return nil, problem("INVALID_ID", "无效的章节 ID")
		}
		b, err := s.findBook(r.PathValue("id"))
		if err != nil {
			return nil, err
		}
		if p := s.planFor(*b); p != nil && p.Records[int(uid)].Bytes > 0 {
			if data, err := s.client.CachedImage(*b, int(uid), r.PathValue("key")); err == nil {
				return imageData(data), nil
			}
		}
		return nil, problem("IMAGE_NOT_FOUND", "本章插图不可用")
	}))
}
