module Main where

import FastBoot (allocHeapRegion)
import GHC.Stable (newStablePtr)
import System.Mem (performMajorGC)
import System.IO (hFlush, stderr, stdout)
import Control.DeepSeq (force)
import Control.Exception (evaluate)

main :: IO ()
main = do
  putStrLn "=== Heap Region Experiment ==="
  hFlush stdout

  -- Test 1: Simple boxed Int (16 bytes)
  putStrLn "\n--- Test 1: Boxed Int ---"
  hFlush stdout
  val' <- evaluate (42 :: Int)
  copied <- allocHeapRegion val' 16
  _ <- newStablePtr copied
  hFlush stderr
  putStrLn $ "copied: " <> show copied
  hFlush stdout
  performMajorGC
  putStrLn $ "after GC: " <> show copied
  hFlush stdout

  -- Test 2: Cons cell (24 bytes)
  putStrLn "\n--- Test 2: Cons cell ---"
  hFlush stdout
  list <- evaluate (force [1..10 :: Int])
  copied_cons <- allocHeapRegion list 24
  _ <- newStablePtr copied_cons
  hFlush stderr
  putStrLn $ "after GC list: " <> show copied_cons
  hFlush stdout
  performMajorGC
  putStrLn $ "after GC list: " <> show copied_cons
  hFlush stdout

  -- Test 3: Infinite list (24 bytes cons cell, thunk tail)
  putStrLn "\n--- Test 3: Infinite list ---"
  hFlush stdout
  inf <- evaluate ([1..] :: [Int])
  copied_inf <- allocHeapRegion inf 24
  _ <- newStablePtr copied_inf
  hFlush stderr
  putStrLn $ "take 5: " <> show (take 5 copied_inf)
  hFlush stdout
  performMajorGC
  putStrLn $ "after GC, take 10: " <> show (take 10 copied_inf)
  hFlush stdout

  putStrLn "\n=== All tests passed ==="
