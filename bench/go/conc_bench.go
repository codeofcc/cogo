// Go 对照组：与 cogo bench_conc.c 等形（8 goroutine × 100k Gosched，GOMAXPROCS=4 高迁移）。
package main

import (
	"fmt"
	"runtime"
	"sync"
	"time"
)

const (
	ncoros = 8
	rounds = 100000
)

func main() {
	runtime.GOMAXPROCS(4)
	var wg sync.WaitGroup
	var total int64
	var mu sync.Mutex
	start := time.Now()
	for k := 0; k < ncoros; k++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for i := 0; i < rounds; i++ {
				runtime.Gosched()
				mu.Lock()
				total++
				mu.Unlock()
			}
		}()
	}
	wg.Wait()
	dt := time.Since(start)
	fmt.Printf("conc: %d goros x %d yields, wall=%.2f ms, %.1f ns/yield\n",
		ncoros, rounds, float64(dt.Microseconds())/1000.0,
		float64(dt.Nanoseconds())/(ncoros*rounds))
}
