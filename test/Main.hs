module Main where

import FastBoot (frozen)

expensiveList :: IO [Int]
expensiveList = do
  putStrLn "computing..."
  pure [1..100]

main :: IO ()
main = do
  let result = frozen "/tmp/test.snap" expensiveList
  putStrLn $ "result length: " <> show (length result)
