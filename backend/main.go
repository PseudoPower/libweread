package main

import (
	"flag"
	"fmt"
	"io/fs"
	"log"
	"net/http"
	"os"
	"path/filepath"
	"time"

	"local/weread/backend/internal/server"
	"local/weread/webui"
)

func main() {
	port := flag.Int("port", 8080, "local HTTP port")
	web := flag.String("web", "", "serve UI from source directory")
	offline := flag.Bool("demo", false, "offline only, no account storage or remote requests")
	data := flag.String("data", ".weread-web", "directory for the private local session")
	flag.Parse()
	if !*offline {
		if err := os.MkdirAll(*data, 0700); err != nil {
			log.Fatal(err)
		}
	}
	s, err := server.New(filepath.Join(*data, "session.kv"), *offline, nil)
	if err != nil {
		log.Fatal(err)
	}
	defer s.Close()
	assets := fs.FS(webui.Files)
	if *web != "" {
		assets = os.DirFS(*web)
	}
	addr := fmt.Sprintf("127.0.0.1:%d", *port)
	srv := &http.Server{Addr: addr, Handler: s.Routes(assets), ReadHeaderTimeout: 5 * time.Second, IdleTimeout: 60 * time.Second}
	log.Printf("WeRead http://%s  ·  http://%s/debug", addr, addr)
	log.Fatal(srv.ListenAndServe())
}
