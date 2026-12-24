package demo

import (
	"bytes"
	"image"
	"image/color"
	"image/jpeg"
	"image/png"
	"math"
	"math/rand"
	"sync"
)

// Deterministic raster fixtures keep the demo independent of CDN availability.
func envelope() []byte {
	im := image.NewRGBA(image.Rect(0, 0, 52, 40))
	for y := 2; y < 38; y++ {
		for x := 1; x < 51; x++ {
			ink := color.RGBA{246, 225, 191, 255}
			if x < 4 || x >= 48 || y < 5 || y >= 35 || abs(y+abs(x-26)*4/5-23) < 2 {
				ink = color.RGBA{166, 83, 53, 255}
			}
			im.SetRGBA(x, y, ink)
		}
	}
	var buf bytes.Buffer
	_ = png.Encode(&buf, im)
	return buf.Bytes()
}

var Ferry = sync.OnceValue(func() []byte {
	const w, h = 1080, 358
	im := image.NewRGBA(image.Rect(0, 0, w, h))
	rng := rand.New(rand.NewSource(13))
	for y := 0; y < h; y++ {
		for x := 0; x < w; x++ {
			u, v := float64(x), float64(y)
			mist := math.Abs(v-220) / 250
			col := color.RGBA{uint8(239 - 76*mist), uint8(232 - 46*mist), uint8(210 - 27*mist), 255}
			if math.Hypot(u-747, v-93) < 45 {
				col = color.RGBA{231, 151, 102, 255}
			}
			for layer := 0; layer < 4; layer++ {
				l := float64(layer)
				ridge := 62 + 43*l + 90*math.Sin(u/364) + 42*math.Sin(u/110+l*4) + 8*math.Cos(u/29-l) + 4*math.Sin(u/9+l) + rng.Float64()*3
				if v >= ridge && v < 220+4*l {
					light := 155 - 40*l + (v-ridge)*0.41
					col = color.RGBA{uint8(light), uint8(light + 28), uint8(light + 22), 255}
				}
			}
			if y > 224 && math.Abs(u-745) < rng.Float64()*74 && y%6 < 2 {
				col = color.RGBA{237, 186, 132, 255}
			}
			grain := rng.Intn(13) - 6
			col.R += uint8(grain)
			col.G += uint8(grain)
			col.B += uint8(grain)
			im.SetRGBA(x, y, col)
		}
	}
	for i := 0; i < 165; i++ {
		x, y := rng.Intn(w), 239+rng.Intn(h-239)
		for j := 0; j < rng.Intn(100)+15; j++ {
			im.SetRGBA(x+j, y, color.RGBA{164, 179, 164, 255})
		}
	}
	ink := color.RGBA{39, 69, 66, 255}
	for y := 0; y < 40; y++ {
		for x := -68; x <= 68; x++ {
			if (y >= 25 && y < 37 && abs(x) < 68-2*(y-25)) ||
				(y < 25 && (x+12)*(x+12)+(y-30)*(y-30) < 490) ||
				(x >= 24 && x < 30 && y > 2 && y < 26) || (x == y+10) {
				im.SetRGBA(x+419, y+231, ink)
			}
		}
	}
	var buf bytes.Buffer
	_ = jpeg.Encode(&buf, im, &jpeg.Options{Quality: 87})
	return buf.Bytes()
})

func abs(n int) int {
	if n < 0 {
		return -n
	}
	return n
}

var Planet = sync.OnceValue(func() []byte { return starChart(960, 400) })
var orbitCover = sync.OnceValue(func() []byte { return starChart(160, 230) })

func starChart(w, h int) []byte {
	im := image.NewRGBA(image.Rect(0, 0, w, h))
	rng := rand.New(rand.NewSource(34))
	r := float64(min(w, h)) * .30
	for y := 0; y < h; y++ {
		for x := 0; x < w; x++ {
			dx, dy := (float64(x)-float64(w)/2)/r, (float64(y)-float64(h)/2)/r
			d := math.Hypot(dx, dy)
			c := color.RGBA{28, 39, 60, 255}
			if rng.Intn(350) == 0 {
				c = color.RGBA{244, 226, 181, 255}
			}
			if d < 1 {
				t := math.Sqrt(1 - d*d)
				light := math.Max(0, 0.6*t-0.5*dx-0.4*dy)
				light *= .93 + .07*math.Sin(30*dy+math.Sin(6*dx))
				c = color.RGBA{uint8(64 + 190*light), uint8(55 + 139*light), uint8(71 + 65*light), 255}
			}
			ring := math.Hypot(dx*.56, (dy+.29*dx)*2.8)
			if (d > 1 || dy+.29*dx > 0) && (math.Abs(ring-1) < .032 || math.Abs(ring-1.14) < .009) {
				c = color.RGBA{211, 196, 162, 255}
			}
			im.SetRGBA(x, y, c)
		}
	}
	var buf bytes.Buffer
	_ = png.Encode(&buf, im)
	return buf.Bytes()
}
