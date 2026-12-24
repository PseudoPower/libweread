package server

import (
	"context"
	"time"

	wr "local/weread/backend/internal/weread"
)

// Full EPUB downloads and chapter caching share a single native client.
type download struct {
	Kind    string      `json:"kind"`
	UID     int         `json:"uid"`
	Version int         `json:"version"`
	BookID  string      `json:"bookId"`
	Title   string      `json:"title"`
	State   string      `json:"state"`
	Done    int         `json:"done"`
	Total   int         `json:"total"`
	Bytes   int64       `json:"bytes,omitempty"`
	Error   *wr.Failure `json:"error,omitempty"`
}
type job struct {
	only   *int // optional target chapter UID, including zero
	kind   string
	id     string
	ctx    context.Context
	cancel context.CancelFunc
	done   chan struct{}
	native bool
}

// A progress snapshot is immutable once published to SSE.
func (s *Server) publish(d download) {
	s.mu.Lock()
	defer s.mu.Unlock()
	s.state.Download = &d
	s.state.Memory = s.client.Metrics()
	s.signal()
}

func (s *Server) downloading() bool {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.job != nil
}

func (s *Server) stopDownload(id, kind string) <-chan struct{} {
	s.mu.Lock()
	defer s.mu.Unlock()
	if j := s.job; j != nil && (id == "" || id == j.id && kind == j.kind) {
		j.cancel()
		if j.native {
			s.client.Cancel(true)
		}
		return j.done
	}
	return nil
}

func (s *Server) startDownload(id, kind string, only *int) (download, error) {
	if !validID.MatchString(id) {
		return download{}, problem("INVALID_ID", "无效的书籍 ID")
	}
	select {
	case s.slot <- struct{}{}:
	default:
		return download{}, problem("BUSY", "正在读取数据，请稍后重试")
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.state.NetworkOff {
		s.release()
		return download{}, networkOff()
	}
	if s.job != nil || !s.state.LoggedIn {
		s.release()
		return download{}, problem("BUSY", "已有下载任务或登录状态已改变")
	}
	ctx, cancel := context.WithCancel(context.Background())
	j := &job{only: only, kind: kind, id: id, ctx: ctx, cancel: cancel, done: make(chan struct{})}
	d := download{Kind: kind, BookID: id, State: "running"}
	s.state.Download = &d
	s.job = j
	s.signal()
	go s.runDownload(j, d)
	return d, nil
}

// Own the native client while processing a chapter. Between chapters, allow
// normal reader requests through, but keep the writer bound to its account.
func (s *Server) runDownload(j *job, d download) {
	s.mu.Lock()
	j.native = true
	s.mu.Unlock()
	var err error
	if j.kind == "cache" {
		err = s.buildCache(j, &d)
	} else {
		err = s.buildEPUB(j, &d)
	}
	s.mu.Lock()
	j.native = false
	s.client.Cancel(false)
	switch {
	case err == nil:
		d.State = "ready"
		if j.only != nil && d.Done < d.Total {
			d.State = "paused"
		}
	case j.ctx.Err() != nil:
		d.State = "canceled"
		if j.kind == "cache" {
			d.State = "paused"
		}
	default:
		d.State = "failed"
		d.Error = failureOf(err)
	}
	j.cancel()
	s.job = nil
	s.state.Download = &d
	s.syncLocked()
	s.signal()
	s.mu.Unlock()
	s.release()
	close(j.done)
}

// Never cancel a reader borrowing the lane between download requests.
func (s *Server) yieldDownload(j *job, delay time.Duration) {
	s.mu.Lock()
	j.native = false
	s.client.Cancel(false)
	s.mu.Unlock()
	s.release()
	if delay > 0 {
		timer := time.NewTimer(delay)
		select {
		case <-j.ctx.Done():
			timer.Stop()
		case <-timer.C:
		}
	}
	s.acquire(context.Background())
	s.mu.Lock()
	j.native = true
	s.mu.Unlock()
}
