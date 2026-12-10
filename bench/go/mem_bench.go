// Go 对照组：驻留协程内存。100k goroutine 各持 64B 状态 + 一次 channel 通信后驻留。
// 读 /proc/self/status VmRSS/VmSize 直算每协程字节。
package main

import (
	"bufio"
	"fmt"
	"os"
	"strconv"
	"strings"
	"sync"
	"time"
)

const n = 100000

func rssKB() (rss, size int) {
	f, _ := os.Open("/proc/self/status")
	defer f.Close()
	sc := bufio.NewScanner(f)
	for sc.Scan() {
		line := sc.Text()
		if strings.HasPrefix(line, "VmRSS:") {
			v, _ := strconv.Atoi(strings.TrimSpace(strings.TrimSuffix(strings.Fields(line)[1], "")))
			rss = v
		}
		if strings.HasPrefix(line, "VmSize:") {
			v, _ := strconv.Atoi(strings.TrimSpace(strings.Fields(line)[1]))
			size = v
		}
	}
	return
}

func main() {
	var wg sync.WaitGroup
	chans := make([]chan int, n)
	base_rss, base_size := rssKB()
	start := time.Now()
	for i := 0; i < n; i++ {
		chans[i] = make(chan int, 1)
		wg.Add(1)
		go func(i int) {
			defer wg.Done()
			var st [8]int64 // 64B 协程私有状态
			st[0] = int64(i)
			<-chans[i] // 等主线程触碰一次（真实驻留）
			_ = st
		}(i)
	}
	time.Sleep(300 * time.Millisecond)
	rss, size := rssKB()
	for i := 0; i < n; i++ {
		chans[i] <- 1
	}
	wg.Wait()
	dt := time.Since(start)
	fmt.Printf("mem: %d goros resident, spawn wall=%.0f ms\n", n, float64(dt.Microseconds())/1000.0)
	fmt.Printf("  base RSS=%d KB, with-goros RSS=%d KB -> %.0f B/goro (VmSize %d->%d KB, %.0f KB/goro virt)\n",
		base_rss, rss, float64(rss-base_rss)*1024.0/n, base_size, size, float64(size-base_size)/n)
}
