package server

import (
	"context"
	"errors"
	"net/http"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"sync"
	"time"

	"local/weread/backend/internal/demo"
	wr "local/weread/backend/internal/weread"
)

// Captured by value so the standalone inspector never refers to mutable caches.
type selection struct {
	Origin    string     `json:"origin"`
	Local     bool       `json:"local"`
	Footnotes int        `json:"footnotes"`
	Images    []wr.Image `json:"images,omitempty"`
	Book      wr.Book    `json:"book"`
	Chapter   wr.Chapter `json:"chapter"`
	Preview   bool       `json:"preview"`
	Meta      bool       `json:"meta"`
	Full      bool       `json:"full"`
}
type status struct {
	NetworkOff bool        `json:"networkOff"`
	Download   *download   `json:"download,omitempty"`
	Reading    *selection  `json:"reading,omitempty"`
	Mode       string      `json:"mode"`
	Offline    bool        `json:"offline"`
	LoggedIn   bool        `json:"loggedIn"`
	User       string      `json:"user"`
	Phase      string      `json:"phase"`
	Error      *wr.Failure `json:"error,omitempty"`
	FailedAt   string      `json:"failedAt,omitempty"`
	Memory     wr.Metrics  `json:"memory"`
}
type entry struct {
	wr.Trace
	ID      int64       `json:"id"`
	At      time.Time   `json:"at"`
	Mode    string      `json:"mode"`
	Failure *wr.Failure `json:"error,omitempty"`
}
type shelf struct {
	Books   []wr.Book `json:"books"`
	SyncKey int64     `json:"synckey,string"`
	Full    bool      `json:"full"`
}
type catalog struct {
	Chapters []wr.Chapter `json:"chapters"`
	SyncKey  int64        `json:"synckey,string"`
}

type Server struct {
	// Native calls and caches share a single cancellable lane.
	slot     chan struct{}
	client   *wr.Client
	path     string
	liveMock wr.Mock
	shelf    *shelf
	catalogs map[string]*catalog
	local    map[string]*publication
	plan     *offlinePlan
	job      *job // guarded by mu

	// The UI can always observe a snapshot, even during a blocking poll.
	mu       sync.Mutex
	state    status
	qr       []byte
	cancel   context.CancelFunc
	revision int64
	changed  chan struct{}
	logs     []entry
}

func New(path string, offline bool, liveMock wr.Mock) (*Server, error) {
	s := &Server{slot: make(chan struct{}, 1), path: path, liveMock: liveMock, changed: make(chan struct{})}
	s.state.Offline = offline
	if !offline {
		if err := s.switchClient(false); err != nil {
			return nil, err
		}
		if s.state.LoggedIn {
			return s, nil
		}
	}
	// An empty installation opens with local examples and makes no network requests.
	if err := s.switchClient(true); err != nil {
		return nil, err
	}
	return s, nil
}

func (s *Server) resetCache() {
	s.shelf = nil
	s.plan = nil
	s.catalogs = make(map[string]*catalog)
	s.local = make(map[string]*publication)
}

func (s *Server) switchClient(useDemo bool) error {
	mode, mock := "live", s.liveMock
	if useDemo {
		mode, mock = "demo", demo.Request
	}
	c, err := wr.Open(s.path, mock, s.record)
	if err != nil {
		return err
	}
	dir := filepath.Join(filepath.Dir(s.path), mode+"-cache")
	if err = os.MkdirAll(dir, 0700); err == nil {
		err = c.SetCacheDir(dir)
	}
	if err != nil {
		c.Close()
		return err
	}
	if useDemo {
		if err = c.DemoLogin(); err != nil {
			c.Close()
			return err
		}
	}
	if ok, _ := c.Session(); ok {
		start := time.Now()
		if migration := c.MigrateV2(); migration != nil {
			// Keep the session usable so a shelf refresh can restore the mapping.
			s.operation("wr_store_migrate_v2", start, migration)
		}
	}
	if s.client != nil {
		s.client.Close()
	}
	s.client = c
	s.resetCache()
	s.mu.Lock()
	defer s.mu.Unlock()
	s.state.Reading = nil
	s.state.Download = nil
	s.state.Mode = mode
	s.state.NetworkOff = false
	s.state.Error = nil
	s.state.FailedAt = ""
	s.syncLocked()
	s.signal()
	return nil
}

func (s *Server) syncLocked() {
	s.state.LoggedIn, s.state.User = s.client.Session()
	s.state.Memory = s.client.Metrics()
	if s.state.LoggedIn {
		s.state.Phase = "ready"
	} else {
		s.state.Reading = nil
		s.state.Download = nil
		s.state.Phase = "idle"
		s.resetCache()
	}
}

func (s *Server) snapshot() status {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.state
}

func (s *Server) signal() { s.revision++; close(s.changed); s.changed = make(chan struct{}) }

func (s *Server) record(t wr.Trace) { s.add(t, nil) }

func (s *Server) add(t wr.Trace, failure *wr.Failure) {
	s.mu.Lock()
	defer s.mu.Unlock()
	s.signal()
	if len(s.logs) >= 300 {
		s.logs = s.logs[1:]
	}
	s.logs = append(s.logs, entry{t, s.revision, time.Now(), s.state.Mode, failure})
}

func failureOf(err error) *wr.Failure {
	if err == nil {
		return nil
	}
	var f *wr.Failure
	if errors.As(err, &f) {
		return f
	}
	return &wr.Failure{Name: "INTERNAL", Message: "本地服务异常"}
}

func (s *Server) operation(name string, start time.Time, err error) {
	t := wr.Trace{Method: "LIB", Path: name, Duration: float64(time.Since(start).Microseconds()) / 1000}
	f := failureOf(err)
	if f != nil {
		t.Code = f.Code
		t.Status = f.HTTPStatus
	}
	s.add(t, f)
}

func (s *Server) acquire(ctx context.Context) bool {
	select {
	case s.slot <- struct{}{}:
		return true
	case <-ctx.Done():
		return false
	}
}

func (s *Server) release() { <-s.slot }

func (s *Server) Close() {
	s.stopLogin()
	if done := s.stopDownload("", ""); done != nil {
		<-done
	}
	s.acquire(context.Background())
	s.client.Close()
	s.release()
}

func problem(name, msg string) error { return &wr.Failure{Name: name, Message: msg} }

func (s *Server) startLogin() error {
	if s.snapshot().NetworkOff {
		return networkOff()
	}
	if s.snapshot().Offline {
		return problem("OFFLINE", "当前服务仅启用了离线模式")
	}
	select {
	case s.slot <- struct{}{}:
	default:
		return problem("BUSY", "已有操作进行中")
	}
	if s.downloading() {
		s.release()
		return problem("BUSY", "请先暂停或取消下载任务")
	}
	if s.snapshot().Mode == "demo" {
		if err := s.switchClient(false); err != nil {
			s.release()
			return err
		}
	}
	if s.snapshot().LoggedIn {
		s.release()
		return problem("SIGNED_IN", "当前已登录")
	}
	ctx, cancel := context.WithCancel(context.Background())
	s.mu.Lock()
	s.state.Phase = "starting"
	s.state.Error = nil
	s.state.FailedAt = ""
	s.cancel = cancel
	s.signal()
	s.mu.Unlock()
	go s.login(ctx)
	return nil
}

func (s *Server) stopLogin() {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.cancel != nil {
		s.cancel()
		s.client.Cancel(true)
	}
}

func (s *Server) login(ctx context.Context) {
	start := time.Now()
	c := s.client
	stage := "wr_auth_start_qr"
	image, err := c.StartQR()
	s.operation(stage, start, err)
	phase := "waiting"
	for err == nil && ctx.Err() == nil {
		s.mu.Lock()
		s.state.Phase = phase
		s.qr = image
		s.signal()
		s.mu.Unlock()
		start = time.Now()
		if phase == "confirmed" {
			stage = "wr_auth_login"
			err = c.Login()
			s.operation(stage, start, err)
			if err == nil {
				stage = "wr_store_migrate_v2"
				start = time.Now()
				err = c.MigrateV2()
				s.operation(stage, start, err)
			}
			break
		}
		stage = "wr_auth_poll_qr"
		var next string
		next, err = c.Poll()
		s.operation(stage, start, err)
		if next == "canceled" || next == "expired" {
			phase = next
			break
		}
		if next != "waiting" || phase != "scanned" {
			phase = next
		}
	}
	c.FreeQR()
	s.mu.Lock()
	if ctx.Err() != nil {
		if ok, _ := c.Session(); ok {
			c.Logout()
		}
		phase, err = "canceled", nil
	}
	c.Cancel(false)
	s.cancel()
	s.cancel = nil
	s.qr = nil
	s.syncLocked()
	if err != nil {
		s.state.Phase = "error"
		s.state.Error = failureOf(err)
		s.state.FailedAt = stage
	} else if !s.state.LoggedIn {
		s.state.Phase = phase
	}
	s.signal()
	s.mu.Unlock()
	s.release()
}

func (s *Server) loadShelf(full, refresh bool) (*shelf, error) {
	if refresh && s.snapshot().NetworkOff {
		return nil, networkOff()
	}
	if !refresh && s.shelf != nil {
		return s.shelf, nil
	}
	saved := s.discover()
	start := time.Now()
	s.client.SetMetadataPolicy(refresh)
	if (len(saved) > 0 || s.snapshot().NetworkOff) && !refresh {
		s.client.OfflineMetadata()
	}
	books, key, err := s.client.Shelf(full)
	s.client.SetMetadataPolicy(false)
	if err != nil && len(saved) > 0 && !refresh {
		books = nil
		err = nil
	}
	books = savedShelf(books, saved, refresh)
	name := "wr_shelf_sync_ids + wr_shelf_fetch_books"
	if full {
		name = "wr_shelf_sync_full"
	}
	s.operation(name, start, err)
	if err != nil {
		if s.snapshot().NetworkOff {
			return nil, problem("CACHE_MISS", "当前模拟断网，本机没有可用的书架快照。")
		}
		return nil, err
	}
	s.resetCache()
	s.shelf = &shelf{books, key, full}
	return s.shelf, nil
}

var validID = regexp.MustCompile(`^[a-zA-Z0-9_.-]{1,63}$`)

func (s *Server) findBook(id string) (*wr.Book, error) {
	if !validID.MatchString(id) {
		return nil, problem("INVALID_ID", "无效的书籍 ID")
	}
	list, err := s.loadShelf(false, false)
	if err != nil {
		return nil, err
	}
	for i, b := range list.Books {
		if b.ID == id {
			return &list.Books[i], nil
		}
	}
	return nil, problem("BOOK_NOT_FOUND", "书架中找不到这本书")
}

func (s *Server) catalog(id string, refresh bool) (*catalog, error) {
	if list := s.catalogs[id]; list != nil && !refresh {
		return list, nil
	}
	start := time.Now()
	s.client.SetMetadataPolicy(refresh)
	if s.snapshot().NetworkOff {
		if refresh {
			return nil, networkOff()
		}
		s.client.OfflineMetadata()
	}
	items, key, err := s.client.Catalog(id)
	s.client.SetMetadataPolicy(false)
	s.operation("wr_book_get_chapters", start, err)
	if err != nil {
		if s.snapshot().NetworkOff {
			return nil, problem("CACHE_MISS", "当前模拟断网，本书没有本地目录。")
		}
		return nil, err
	}
	list := &catalog{items, key}
	s.catalogs[id] = list
	return list, nil
}

func (list *catalog) chapter(uid int) (wr.Chapter, bool) {
	for _, ch := range list.Chapters {
		if ch.UID == uid {
			return ch, true
		}
	}
	return wr.Chapter{}, false
}

func (s *Server) read(book *wr.Book, uid int, preview, meta bool) (any, error) {
	var list *catalog
	var err error
	if preview || meta {
		if s.snapshot().NetworkOff {
			return nil, networkOff()
		}
		list, err = s.catalog(book.ID, false)
	} else {
		list, err = s.bookCatalog(book, false)
	}
	if err != nil {
		return nil, err
	}
	selected, found := list.chapter(uid)
	if !found {
		return nil, problem("CHAPTER_NOT_FOUND", "章节不在目录中")
	}
	if book.Local && !preview && !meta {
		start := time.Now()
		data, err := s.client.ReadEPUB(*book, selected)
		s.operation("wr_epub_read_chapter", start, err)
		if err == nil {
			return s.readResult(*book, selected, data, false, false), nil
		}
		// Discard any provisional callbacks on a corrupt or removed file.
		book.Local = false
		delete(s.local, book.ID)
		return s.read(book, uid, false, false)
	}
	if !preview && !meta {
		if p := s.planFor(*book); p != nil {
			if _, ok := p.Records[uid]; ok {
				start := time.Now()
				data, err := s.readCached(p, *book, selected)
				s.operation("wr_offline_read_chapter", start, err)
				if err == nil {
					return s.readResult(*book, selected, data, false, false), nil
				}
				if s.snapshot().NetworkOff {
					return nil, err
				}
			}
		}
		if s.snapshot().NetworkOff {
			return nil, problem("CACHE_MISS", "当前模拟断网，本章尚未缓存。恢复联网后可继续下载。")
		}
		// A persisted catalog intentionally omits resource URLs. On an online
		// miss, obtain the actual chapter descriptor from the service.
		if s.catalogs[book.ID] == nil {
			online, err := s.catalog(book.ID, false)
			if err != nil {
				return nil, err
			}
			selected, found = online.chapter(uid)
			if !found {
				return nil, problem("CHAPTER_NOT_FOUND", "章节不在当前目录中")
			}
		}
	}
	for attempt := 0; ; attempt++ {
		start := time.Now()
		data, err := s.client.Read(*book, selected, preview, meta)
		name := "wr_book_download_chapter"
		if book.Format == "epub" {
			name = "wr_book_read_elements"
		}
		s.operation(name, start, err)
		var f *wr.Failure
		if attempt == 0 && errors.As(err, &f) && f.Name == "WR_ERR_BOOK_VERSION" && f.Version > 0 && f.Version != book.Version {
			book.Version = f.Version
			book.Local = false
			delete(s.local, book.ID)
			continue
		}
		if err != nil {
			return nil, err
		}
		return s.readResult(*book, selected, data, preview, meta), nil
	}
}

func (s *Server) readResult(book wr.Book, selected wr.Chapter, data wr.Content, preview, meta bool) any {
	reading := &selection{Origin: data.Origin, Local: data.Local, Book: book, Chapter: selected, Preview: preview, Meta: meta, Full: s.shelf.Full, Images: data.Images}
	for _, e := range data.Elements {
		if e.Type == "footnote" {
			reading.Footnotes++
		}
	}
	s.mu.Lock()
	s.state.Reading = reading
	s.signal()
	s.mu.Unlock()
	return struct {
		wr.Content
		Version int `json:"version"`
	}{data, book.Version}
}

type action func(*http.Request) (any, error)

func (s *Server) serial(fn action) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		// Keep requests from occupying HTTP connections behind a 65-second QR poll.
		st := s.snapshot()
		if !st.LoggedIn && r.URL.Path != "/api/auth/demo" && r.URL.Path != "/api/debug/network" {
			reply(w, nil, &wr.Failure{Code: -8, Name: "WR_ERR_NOT_LOGGED_IN", Message: "请先登录"})
			return
		}
		if !st.LoggedIn && (st.Phase == "starting" || st.Phase == "waiting" || st.Phase == "scanned" || st.Phase == "confirmed") {
			reply(w, nil, problem("BUSY", "请先取消扫码登录"))
			return
		}
		if !s.acquire(r.Context()) {
			return
		}
		defer s.release()
		if r.Context().Err() != nil {
			return
		}
		// A queued request must not run against a different account after a switch.
		if current := s.snapshot(); current.Mode != st.Mode || current.LoggedIn != st.LoggedIn {
			reply(w, nil, problem("BUSY", "会话已切换，请重试"))
			return
		}
		if strings.HasPrefix(r.URL.Path, "/api/auth/") && s.downloading() {
			reply(w, nil, problem("BUSY", "请先暂停或取消下载任务"))
			return
		}
		result, err := fn(r)
		var f *wr.Failure
		if errors.As(err, &f) && f.Name == "WR_ERR_AUTH_EXPIRED" {
			s.client.Logout()
		}
		s.mu.Lock()
		before := s.state
		s.syncLocked()
		if s.state != before {
			s.signal()
		}
		s.mu.Unlock()
		if file, ok := result.(attachment); ok {
			file.send(w)
			return
		}
		reply(w, result, err)
	}
}
