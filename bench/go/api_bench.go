// Go 对照组：与 cogo bench_api.c 子命令一一对应（api_bench <mode>）。
// cls/pacer 无 Go 等价 → 输出 N/A。spsc 用 buffered chan 近似（Go 无无锁 ring），
// 在 HISTORY.md 注明不等形。
package main

import (
	"context"
	"fmt"
	"os"
	"runtime"
	"sync"
	"sync/atomic"
	"time"
)

var counter atomic.Int64
var done atomic.Int64

func report(name string, n int, start time.Time) {
	dt := time.Since(start)
	fmt.Printf("%s: %d ops in %d us = %.1f ns/op\n", name, n, dt.Microseconds(),
		float64(dt.Nanoseconds())/float64(n))
}

func main() {
	modes := map[string]func(){
		"spawn": bSpawn, "spawn4k": na("spawn4k (no stack-size control)"), "cls": na("cls"), "mutex": bMutex,
		"mutex_cont": bMutexCont, "cond": bCond, "wg": bWg, "once": bOnce,
		"chan_rdv": func() { bChan(0, "chan_rdv") }, "chan1": func() { bChan(1, "chan1") },
		"chan64": bChan64, "chan_try": bChanTry, "spsc": bSpsc,
		"timer": bTimer, "pacer": na("pacer"), "netio": bNetio, "deadline": bDeadline,
	}
	runtime := os.Args[1]
	f, ok := modes[runtime]
	if !ok {
		fmt.Fprintln(os.Stderr, "unknown mode", runtime)
		os.Exit(2)
	}
	f()
}

func na(name string) func() {
	return func() { fmt.Printf("%s: N/A (no Go equivalent)\n", name) }
}

func bSpawn() {
	const n = 100000
	var wg sync.WaitGroup
	start := time.Now()
	for i := 0; i < n; i++ {
		wg.Add(1)
		go func() { wg.Done() }()
	}
	wg.Wait()
	report("spawn", n, start)
}

func bMutex() {
	const n = 1000000
	var mu sync.Mutex
	start := time.Now()
	for i := 0; i < n; i++ {
		mu.Lock()
		mu.Unlock()
	}
	report("mutex", n, start)
}

func bMutexCont() {
	const per = 125000
	var mu sync.Mutex
	var wg sync.WaitGroup
	start := time.Now()
	for k := 0; k < 8; k++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for i := 0; i < per; i++ {
				mu.Lock()
				counter.Add(1)
				mu.Unlock()
			}
		}()
	}
	wg.Wait()
	report("mutex_cont", 8*per, start)
}

func bCond() {
	const n = 50000
	var mu sync.Mutex
	cv := sync.NewCond(&mu)
	ready := atomic.Bool{} // true = pinger parked on the cond
	var wg sync.WaitGroup
	start := time.Now()
	wg.Add(2)
	go func() { // pinger
		defer wg.Done()
		for i := 0; i < n; i++ {
			mu.Lock()
			for counter.Load() < int64(i+1) {
				ready.Store(true)
				cv.Wait()
				ready.Store(false)
			}
			mu.Unlock()
		}
	}()
	go func() { // ponger
		defer wg.Done()
		for i := 0; i < n; i++ {
			for !ready.Load() {
				runtime.Gosched()
			}
			mu.Lock()
			counter.Store(int64(i + 1))
			cv.Signal()
			mu.Unlock()
		}
	}()
	wg.Wait()
	report("cond", n, start)
}

func bWg() {
	const rounds = 12500
	var inner sync.WaitGroup
	round := atomic.Int64{}
	round.Store(-1)
	for k := 0; k < 8; k++ { // resident workers, same as cogo shape
		go func() {
			for {
				r := round.Load()
				if r < 0 {
					runtime.Gosched()
					continue
				}
				if r >= rounds {
					return
				}
				inner.Done()
				for round.Load() == r {
					runtime.Gosched()
				}
			}
		}()
	}
	start := time.Now()
	for r := 0; r < rounds; r++ {
		inner.Add(8)
		round.Store(int64(r))
		inner.Wait()
	}
	report("wg", rounds*9, start)
}

func bOnce() {
	const n = 1000000
	var once sync.Once
	fired := 0
	once.Do(func() { fired++ })
	start := time.Now()
	for i := 0; i < n; i++ {
		once.Do(func() { fired++ })
	}
	report("once", n, start)
	if fired != 1 {
		fmt.Fprintln(os.Stderr, "once fired", fired)
		os.Exit(1)
	}
}

func bChan(cap int, name string) {
	const n = 100000
	ch := make(chan int64, cap)
	var wg sync.WaitGroup
	start := time.Now()
	wg.Add(2)
	go func() { // producer
		defer wg.Done()
		for i := 0; i < n; i++ {
			ch <- 1
		}
	}()
	go func() { // consumer
		defer wg.Done()
		for i := 0; i < n; i++ {
			if v := <-ch; v != 1 {
				panic("bad value")
			}
		}
	}()
	wg.Wait()
	report(name, n, start)
}

func bChan64() {
	const n = 1000000
	ch := make(chan int64, 64)
	var wg sync.WaitGroup
	start := time.Now()
	wg.Add(2)
	go func() {
		defer wg.Done()
		for i := 0; i < n; i++ {
			ch <- 7
		}
	}()
	go func() {
		defer wg.Done()
		for i := 0; i < n; i++ {
			<-ch
		}
	}()
	wg.Wait()
	report("chan64", n, start)
}

func bChanTry() {
	const n = 1000000
	ch := make(chan int64, 1)
	ch <- 0 // fill
	start := time.Now()
	for i := 0; i < n; i++ {
		select {
		case ch <- 1:
		default:
		}
	}
	report("chan_try", n, start)
}

func bSpsc() {
	const n = 10000000
	ch := make(chan int64, 1024) // closest Go shape; not a lock-free ring
	var wg sync.WaitGroup
	start := time.Now()
	wg.Add(2)
	go func() {
		defer wg.Done()
		for i := 0; i < n; i++ {
			ch <- 3
		}
	}()
	go func() {
		defer wg.Done()
		for i := 0; i < n; i++ {
			if v := <-ch; v != 3 {
				panic("bad value")
			}
		}
	}()
	wg.Wait()
	report("spsc", n, start)
}

func bTimer() {
	const n = 10000
	start := time.Now()
	for i := 0; i < n; i++ {
		t := time.NewTimer(time.Millisecond)
		t.Stop()
	}
	report("timer_arm", n, start)
}

func bNetio() {
	const n = 100000
	r, w, err := os.Pipe()
	if err != nil {
		panic(err)
	}
	var wg sync.WaitGroup
	start := time.Now()
	wg.Add(2)
	go func() { // writer
		defer wg.Done()
		buf := []byte{'x'}
		for i := 0; i < n; i++ {
			if _, err := w.Write(buf); err != nil {
				panic(err)
			}
		}
	}()
	go func() { // reader
		defer wg.Done()
		buf := make([]byte, 1)
		for i := 0; i < n; i++ {
			if _, err := r.Read(buf); err != nil {
				panic(err)
			}
		}
	}()
	wg.Wait()
	report("netio", n, start)
}

func bDeadline() {
	const n = 100000
	start := time.Now()
	for i := 0; i < n; i++ {
		ctx, cancel := context.WithTimeout(context.Background(), time.Second)
		_ = ctx
		cancel()
	}
	report("deadline", n, start)
}
