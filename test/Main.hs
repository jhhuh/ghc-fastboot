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
  putStrLn $ "result: " <> show (take 5 result) <> "..."
  putStrLn $ "length: " <> show (length result)
  -- Force a major GC to test that compact region is properly registered
  putStrLn "forcing major GC..."
  performMajorGC
  -- Access the data again after GC
  putStrLn $ "after GC: " <> show (take 5 result) <> "..."
  putStrLn $ "length after GC: " <> show (length result)
