module Main where

import Control.DeepSeq (force)
import Control.Exception (evaluate)
import FastBoot (frozen)
import System.Mem (performMajorGC)

expensiveList :: IO [Int]
expensiveList = do
  putStrLn "computing..."
  evaluate (force [1..100])

main :: IO ()
main = do
  let result = frozen "/tmp/test-fastboot.snap" expensiveList

  -- Force evaluation of a thawed value
  let s = show (take 5 result)
  s `seq` putStrLn ("result: " <> s <> "...")
  putStrLn $ "length: " <> show (length result)

  -- Force a major GC to verify compact region is properly registered
  putStrLn "forcing major GC..."
  performMajorGC

  -- Access the data again after GC — this would segfault if the
  -- compact region were not registered with the GC
  let s2 = show (take 5 result)
  s2 `seq` putStrLn ("after GC: " <> s2 <> "...")
  putStrLn $ "length after GC: " <> show (length result)

  -- Multiple GC cycles to stress-test
  putStrLn "stress test: 10 major GC cycles..."
  sequence_ [ do
      performMajorGC
      let v = show (length result)
      v `seq` return ()
    | _ <- [1..10 :: Int] ]
  putStrLn "stress test passed"
