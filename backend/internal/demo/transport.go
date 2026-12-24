package demo

// The sample transport replaces HTTP only. Each response is decoded by libweread.
import (
	"archive/tar"
	"archive/zip"
	"bytes"
	"encoding/json"
	"fmt"
	"html"
	"net/url"
	"strconv"
	"strings"
	"unicode/utf8"
)

type sample struct {
	id, title, author, format string
	chapters                  []string
	texts                     []string
}

var demoBooks = []sample{
	{"mist", "山海来信", "沈知远", "epub",
		[]string{"雾中的渡口", "寄往北方的信", "半山旧宅", "守灯人", "晚潮", "归航"},
		[]string{
			`天刚蒙蒙亮，我就到了渡口。江面上起了很大的雾，远处的山只剩下一道淡青色的轮廓，像是有人把一张水墨画浸在了水里，还没来得及捞起来。

码头比我记忆中的小了许多。石阶一直伸进江里，最后两级没在水下，长着一层薄薄的青苔。我把行李放在脚边，在一根系船的木桩上坐了下来。

十七年了。我想，上一次从这里出发的时候，父亲也曾坐在这根木桩上。他的手里攥着一张船票，风把票角吹得来回颤动。那时我急着去看山那边的世界，竟没有好好看一眼他的脸。

“要过江吗？”

我回过头。一个穿蓝布褂子的老人站在雾里，手里提着一盏还亮着的马灯。灯光落在潮湿的石板上，像一小片安静的落日。

“去白石镇。”我说。

老人点点头，把灯挂在船头的铁钩上。他解开缆绳，船身轻轻碰了一下岸。木板下面传来空荡荡的回声，惊起了几只栖在芦苇丛里的水鸟。

我跨上船，从上衣口袋里摸出那封信。信纸折了四折，折痕处已经发白。三天前，它被人从两千里外的白石镇寄到我手上，信封上只有我的名字，字迹却是父亲的。

父亲已经去世七年了。

船慢慢离岸。我听见竹篙拨开水的声音，一声，又一声。雾在我们身后重新合拢，不一会儿，连那盏挂在渡口的灯也看不见了。`,
			`邮戳上的日期是九月初七。那天北方刚下过第一场秋雨，我在楼下修一辆很久没有骑过的自行车。邮递员从绿色的帆布袋里翻出一个牛皮纸信封，问我是不是从南方来的。

“寄信的人说，你认得这棵树。”他指着信封背面。

那是一棵老樟树。父亲画的樟树总是向左倾斜，因为右边要给屋檐留出一块地方。我小时候在树下埋过一个铁皮盒，里面装着六枚贝壳和一把黄铜钥匙。

我拆开信封。信纸上只有一行字，请我在秋潮到来以前，回家开一次窗。`,
			`从码头到半山有一百二十七级石阶。数到九十六的时候，我忽然闻到一阵桂花香。墙头探出来一枝，金黄的花落进我敞开的衣领。

老宅的门没有上锁，推开时铰链发出悠长的响声。院子里那棵樟树已经高过了屋顶，右边的枝丫果然绕过了屋檐。

窗上挂着一把黄铜小锁。我沿着树根挖下去，没费多少力气就摸到了锈迹斑斑的铁盒。`,
			`推开木窗，正对着江心那座废弃的灯塔。玻璃窗上还贴着一张褪了色的航线图，细细的红线从山脚一直延伸到海口。

傍晚，渡我过江的老人带来一篮橘子。他说父亲年轻的时候守过灯，每到秋天，候鸟就在灯下盘旋。为了让它们不至于一头撞在玻璃上，他总会拉上半幅蓝布。

“灯塔关了以后，他就把灯移到了这扇窗后面。”老人说。`,
			`黄昏时潮水果然来了。最初只是江面上一道银白色的线，不一会儿，屋里的玻璃杯竟也跟着微微发颤。

我在窗台下面找到了一盏煤油灯。灯座底下压着厚厚一叠信，每个信封上都写着不同的年份。老人答应过父亲，每年只寄出一封，直到我回来。

点亮灯的那一刻，江面上有人用手电筒闪了三下。我也照着做了，尽管我还不知道这是什么意思。`,
			`第二天清晨我没有赶第一班船。桌上摊着一张白纸，我花了很长时间才写好开头。

“爸，我已经到家了。窗子开着，风也很好。”

远处传来渡船靠岸的汽笛声。我把信折好，放回那只铁皮盒。出门的时候，阳光刚好越过山脊，把石阶一级一级照亮。`,
		}},
	{"garden", "时间的花园", "林夏", "epub", []string{"种子醒来", "一平方米的春天", "雨水日历"}, []string{
		"在我搬进这间公寓的第三个冬天，一粒不知从哪里来的种子在窗缝里发芽了。它把两片叶子紧紧并在一起，像一本还没有翻开的书。\n\n我用一只旧茶杯做花盆，杯底垫上碎瓦片。每天起床后第一件事，就是把杯子转向阳光。",
		"阳台只有一平方米。薄荷占了东边，番茄靠着栏杆，最窄的角落里挤着一小丛野草。\n\n春天来的时候，它们竟然都开了花。",
		"从三月起，我在挂历上用蓝铅笔标出每一个雨天。到了六月，那些小小的蓝点已经连成一条河。"}},
	{"orbit", "星际漫游手记", "周子衡", "epub", []string{"离开轨道", "蓝色的夜晚", "返程窗口"}, []string{
		"离开轨道以前，我们最后一次校对了钟表。飞船上的时间比地面慢了半秒，足够让一句告别的话听起来带着犹豫。\n\n舷窗外，大片陆地正转入阴影。海岸线的灯火逐一点亮，把整颗行星缝成一个发光的球。",
		"日落持续了整整四小时。这里的尘埃把阳光染成了淡蓝色，连影子也带着潮湿的气息。\n\n我们关掉舱里的灯，谁也没有说话。",
		"导航仪亮起绿色的箭头时，厨房里刚刚飘出烤面包的香气。回家的路从一个寻常的早晨开始。"}},
	{"city", "城市散步指南", "许言", "txt", []string{"沿河向西", "没有招牌的店", "末班电车"}, []string{
		"从旧桥出发，沿河向西走。先别急着过马路，桥下有一条被梧桐叶盖住的小径。\n\n每天清晨，卖花的人会从这里推着车经过。他总在第三棵树下停一会儿，把一枝折断的花插进石墙。",
		"街角的小店没有招牌，只有一张写着营业时间的纸。门一推开，就能闻到新磨的咖啡和旧书页的味道。",
		"末班电车沿着湿漉漉的街道往前开。车厢里只有我和一个抱着大提琴的姑娘。转弯的时候，琴弦轻轻响了一声。"}},
	{"forest", "林间笔记", "陈沐", "epub", []string{"松针铺成的小路", "听鸟", "冬至"}, []string{
		"走进林子，脚步就轻了。落了一地的松针把鞋底的声音藏了起来，偶尔有松果从树梢坠下，滚进路边的草丛。\n\n我把手贴在树干上。阳光照着的那一面，竟然是暖的。",
		"最早开口的是一只乌鸫。它把一小段旋律重复了三遍，等了很久，山谷那边才传来应答。",
		"冬至这天，影子从林子的一端伸到另一端。我们在雪地上看见一行细小的足迹，绕着一棵树走了整整两圈。"}},
	{"island", "岛屿与风", "叶青", "txt", []string{"海图的边缘", "南风", "白色屋顶"}, []string{
		"海图的边缘有一座没有名字的小岛。船长用铅笔在旁边画了一只鸟，说那是他认路的记号。\n\n午后风平浪静，岛上的白房子从海天之间一点点升了起来。",
		"南风吹了三天。晒在院子里的白床单鼓成了一面帆，孩子们在下面假装远航。",
		"每年入夏以前，岛民都要给屋顶刷一层白漆。站在山顶往下看，整个村庄像一群停在岸边的海鸥。"}},
}

func encoded(v any) (int, []byte) { b, _ := json.Marshal(v); return 200, b }
func Request(target string, body []byte) (int, []byte) {
	u, _ := url.Parse(target)
	q := u.Query()
	var req struct {
		BookIDs []string `json:"bookIds"`
	}
	if len(body) > 0 && json.Unmarshal(body, &req) != nil {
		return 400, nil
	}
	switch u.Path {
	case "/demo/orbit.png":
		return 200, orbitCover()
	case "/demo/ferry.tar":
		var buf bytes.Buffer
		w := tar.NewWriter(&buf)
		jpg := Ferry()
		w.WriteHeader(&tar.Header{Name: "images/ferry.jpg", Size: int64(len(jpg)), Mode: 0600})
		w.Write(jpg)
		w.Close()
		return 200, buf.Bytes()
	case "/shelf/sync", "/shelf/syncbook":
		ids := []string{}
		var books []any
		for _, b := range demoBooks {
			ids = append(ids, b.id)
			book := map[string]any{"bookId": b.id, "title": b.title, "author": b.author, "format": b.format, "version": 1, "chapterSize": len(b.chapters)}
			if b.id == "orbit" {
				book["cover"] = "https://res.weread.qq.com/demo/orbit.png"
			}
			books = append(books, book)
		}
		if q.Has("onlyBookid") {
			return encoded(map[string]any{"bookIds": ids, "bookCount": len(ids), "synckey": 1})
		}
		return encoded(map[string]any{"books": books, "synckey": 1})
	case "/book/chapterInfos":
		for _, b := range demoBooks {
			if len(req.BookIDs) != 1 || b.id != req.BookIDs[0] {
				continue
			}
			var updated []any
			for i, title := range b.chapters {
				chapter := map[string]any{"chapterUid": 101 + i, "chapterIdx": i + 1, "title": title, "wordCount": utf8.RuneCountInString(b.texts[i])}
				if b.id == "mist" && i == 0 {
					chapter["tar"] = "https://res.weread.qq.com/demo/ferry.tar"
				}
				updated = append(updated, chapter)
			}
			return encoded(map[string]any{"data": []any{map[string]any{"bookId": b.id, "updated": updated, "synckey": 1}}})
		}
	case "/book/chapterdownload":
		uid, _ := strconv.Atoi(strings.TrimPrefix(q.Get("chapters"), "0,"))
		i := uid - 101
		for _, b := range demoBooks {
			if b.id != q.Get("bookId") || i < 0 || i >= len(b.texts) {
				continue
			}
			text := b.texts[i]
			if q.Get("preview") == "1" {
				text = strings.Split(text, "\n")[0]
			}
			var buf bytes.Buffer
			if b.format == "txt" {
				w := tar.NewWriter(&buf)
				w.WriteHeader(&tar.Header{Name: "chapter.txt", Size: int64(len(text)), Mode: 0600})
				w.Write([]byte(text))
				w.Close()
			} else {
				w := zip.NewWriter(&buf)
				f, _ := w.Create("OEBPS/Text/chapter.xhtml")
				fmt.Fprintf(f, "<html>\n<head><title>%s</title></head>\n<body>\n", b.chapters[i])
				illustrated := i == 0 && q.Get("preview") != "1"
				letter := b.id == "mist" && i == 1 && q.Get("preview") != "1"
				if letter {
					fmt.Fprintf(f, "<h2>%s</h2>", b.chapters[i])
				}
				for j, p := range strings.Split(text, "\n\n") {
					if illustrated && b.id == "mist" && j == 2 {
						fmt.Fprintln(f, `<img src="https://res.weread.qq.com/wrepub/ferry.jpg" alt="江雾里的渡船"/>`)
					}
					if illustrated && b.id == "orbit" && j == 1 {
						fmt.Fprintln(f, `<img alt="掠过行星环" src="../Images/orbit.png"/>`)
					}
					line := html.EscapeString(p)
					switch {
					case illustrated && b.id == "mist" && j == 0:
						line = strings.Replace(line, "渡口", `渡口<img class="qqreader-footnote" src="note.png" alt="白石渡，旧时往返白石镇的渡口。"/>`, 1)
					case letter && j == 0:
						line = strings.Replace(line, "九月初七", `九月初七<img class="mark qqreader-footnote" alt="这里的日期按农历计算。"/>`, 1)
						line = strings.Replace(line, "信封", `信封<img class="s-pic" style="height:1em" src="../Images/letter.png" alt="信封"/>`, 1)
					case letter && j == 2:
						fmt.Fprintln(f, `<img src="../Images/ferry.jpg" alt="江雾里的渡船"/>`)
					case letter && j == 3:
						line = strings.Replace(line, "。", "。<br/>", 1)
					}
					fmt.Fprintf(f, "  <p>%s</p>\n", line)
				}
				fmt.Fprint(f, "</body>\n</html>")
				if letter {
					pic, _ := w.Create("OEBPS/Images/letter.png")
					pic.Write(envelope())
					pic, _ = w.Create("OEBPS/Images/ferry.jpg")
					pic.Write(Ferry())
				}
				if illustrated && b.id == "orbit" {
					pic, _ := w.Create("OEBPS/Images/orbit.png")
					pic.Write(Planet())
				}
				w.Close()
			}
			return 200, buf.Bytes()
		}
	}
	return 404, []byte("{}")
}
