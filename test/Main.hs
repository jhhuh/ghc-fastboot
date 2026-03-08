module Main where

import Control.DeepSeq (force)
import Control.Exception (evaluate)
import FastBoot (frozen)

expensiveList :: IO [Int]
expensiveList = do
  putStrLn "computing..."
  evaluate (force [1..100])

main :: IO ()
main = do
  let result = frozen "/tmp/test.snap" expensiveList
  putStrLn $ "result length: " <> show (length result)
