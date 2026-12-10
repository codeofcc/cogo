// Go 对照组：与 cogo bench_switch.c 等形（self-yield / ping-pong / suspend-wake）。
// 口径：单调时钟直读，N 与 cogo 相同；GOMAXPROCS 在 main 里按形态设。
package main

import (
	"fmt"
	"runtime"
	"time"
)

const (
	yieldRounds = 200000
	ppRounds    = 100000
	swRounds    = 20000
)

func main() {
	runtime.GOMAXPROCS(2)
	fmt.Println("== go scheduler switch benchmark (go" + runtime.Version() + ") ==")

	// 1. self-yield: Gosched = 队列往返
	start := time.Now()
	done := make(chan struct{})
	go func() {
		for i := 0; i < yieldRounds; i++ {
			runtime.Gosched()
		}
		close(done)
	}()
	<-done
	dt := time.Since(start)
	fmt.Printf("  self-yield:   %d yields in %d us = %.1f ns/yield\n",
		yieldRounds, dt.Microseconds(), float64(dt.Nanoseconds())/yieldRounds)

	// 2. ping-pong: A(发→收) x B(收→发)，gate 起爆，main 不介入传递。
	// 传递总数 = A 发 100k + B 发 100k = 2*PP_ROUNDS，收支自平衡。
	ch := make(chan int)
	gate := make(chan struct{})
	fin := make(chan struct{})
	go func() {
		<-gate
		for i := 0; i < ppRounds; i++ {
			ch <- 1
			<-ch
		}
		close(fin)
	}()
	go func() {
		<-gate
		for i := 0; i < ppRounds; i++ {
			<-ch
			ch <- 2
		}
	}()
	close(gate)
	start = time.Now()
	<-fin
	dt = time.Since(start)
	fmt.Printf("  ping-pong:    %d switches in %d us = %.1f ns/switch\n",
		ppRounds*2, dt.Microseconds(), float64(dt.Nanoseconds())/(ppRounds*2))

	// 3. suspend/wake: goroutine 停在 channel，另一 OS 线程发值
	wake := make(chan struct{})
	fin2 := make(chan struct{})
	go func() {
		for i := 0; i < swRounds; i++ {
			<-wake // park
		}
		close(fin2)
	}()
	start = time.Now()
	for i := 0; i < swRounds; i++ {
		wake <- struct{}{}
	}
	<-fin2
	dt = time.Since(start)
	fmt.Printf("  suspend/wake: %d round trips in %d us = %.1f ns/round\n",
		swRounds, dt.Microseconds(), float64(dt.Nanoseconds())/swRounds)
}
