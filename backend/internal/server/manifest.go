package server

import (
	"bufio"
	"encoding/json"
	"errors"
	"io"
	"os"
	"path/filepath"

	wr "local/weread/backend/internal/weread"
)

// The catalog changes once per task. The JSONL journal records a receipt only
// after a chapter has been synced, verified and renamed. Incomplete final
// lines are ignored. Resuming compacts the journal before appending again.
type receipt struct {
	UID int `json:"uid"`
	wr.Fingerprint
	Error *wr.Failure `json:"error,omitempty"`
}

type offlinePlan struct {
	publication
	path    string
	Records map[int]wr.Fingerprint
	failed  *receipt
}

func (s *Server) planPath(b wr.Book) (string, error) {
	if b.Format != "txt" && b.Format != "epub" {
		return "", problem("FORMAT", "仅支持 EPUB 和 TXT")
	}
	path, err := s.client.EPUBPath(b)
	if err != nil {
		return "", err
	}
	return filepath.Join(filepath.Dir(path), "offline."+b.Format+".json"), nil
}

func (s *Server) loadCatalog(path string) (*offlinePlan, error) {
	f, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	defer f.Close()
	p := &offlinePlan{path: path, Records: make(map[int]wr.Fingerprint)}
	if json.NewDecoder(io.LimitReader(f, 16<<20)).Decode(&p.publication) != nil || !p.valid(p.Book) {
		return nil, problem("CACHE_CORRUPT", "离线目录损坏")
	}
	if actual, err := s.planPath(p.Book); err != nil || actual != path {
		return nil, problem("CACHE_CORRUPT", "离线目录和当前账号或版本不匹配")
	}
	return p, nil
}

func (s *Server) loadPlan(path string) (*offlinePlan, error) {
	p, err := s.loadCatalog(path)
	if err != nil {
		return nil, err
	}
	journal, err := os.Open(path + "l")
	if errors.Is(err, os.ErrNotExist) {
		return p, nil
	}
	if err != nil {
		return nil, err
	}
	defer journal.Close()
	r := bufio.NewReader(journal)
	for {
		line, err := r.ReadSlice('\n')
		if err == io.EOF || err == bufio.ErrBufferFull {
			break
		}
		if err != nil {
			return nil, err
		}
		var row receipt
		if json.Unmarshal(line, &row) != nil {
			continue
		}
		p.apply(row)
	}
	return p, nil
}

// Keep just the last opened offline catalog in the desktop service.
func (s *Server) planFor(b wr.Book) *offlinePlan {
	path, err := s.planPath(b)
	if err != nil {
		return nil
	}
	if s.plan == nil || s.plan.path != path {
		s.plan, _ = s.loadPlan(path)
	}
	if s.plan == nil || s.plan.Book.ID != b.ID || s.plan.Book.Version != b.Version || s.plan.Book.Format != b.Format {
		return nil
	}
	return s.plan
}

func (p *offlinePlan) apply(row receipt) {
	p.failed = nil
	if row.Bytes == 0 {
		delete(p.Records, row.UID)
		if row.Error != nil {
			p.failed = &row
		}
	} else {
		p.Records[row.UID] = row.Fingerprint
	}
}

func storageError() error {
	return problem("WR_ERR_STORAGE", "保存离线进度失败，请检查可用空间")
}

func writeJSON(path string, appendRow bool, encode func(*json.Encoder) error) error {
	if err := os.MkdirAll(filepath.Dir(path), 0700); err != nil {
		return storageError()
	}
	name, flags := path+".part", os.O_TRUNC
	if appendRow {
		name, flags = path, os.O_APPEND
	} else {
		defer os.Remove(name)
	}
	f, err := os.OpenFile(name, os.O_WRONLY|os.O_CREATE|flags, 0600)
	if err != nil {
		return storageError()
	}
	if err = encode(json.NewEncoder(f)); err == nil {
		err = f.Sync()
	}
	if f.Close() != nil || err != nil {
		return storageError()
	}
	if !appendRow && os.Rename(name, path) != nil {
		return storageError()
	}
	return nil
}

func (p *offlinePlan) record(row receipt) error {
	err := writeJSON(p.path+"l", true, func(enc *json.Encoder) error { return enc.Encode(row) })
	if err == nil {
		p.apply(row)
	}
	return err
}

func (p *offlinePlan) snapshot() (download, []int) {
	d := download{Kind: "cache", BookID: p.Book.ID, Version: p.Book.Version, Title: p.Book.Title, State: "paused", Total: len(p.Chapters)}
	uids := []int{}
	for _, ch := range p.Chapters {
		if r, ok := p.Records[ch.UID]; ok {
			uids = append(uids, ch.UID)
			d.Bytes += int64(r.Bytes)
		}
	}
	d.Done = len(uids)
	if d.Done == d.Total {
		d.State = "ready"
	} else if p.failed != nil {
		d.State, d.UID, d.Error = "failed", p.failed.UID, p.failed.Error
	}
	return d, uids
}
