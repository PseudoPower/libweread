package webui

import "embed"

//go:embed index.html reader/*.js reader/*.css debug/*.js debug/*.css debug/*.html assets/*.svg shared/*.js
var Files embed.FS
