module Main where

import System.IO (hFlush, stdout)
import FastBoot (exitImmediately)

main :: IO ()
main = do
  putStrLn "hello"
  hFlush stdout
  exitImmediately
