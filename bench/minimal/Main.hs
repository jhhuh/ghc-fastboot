module Main where

import System.IO (hFlush, stdout)

main :: IO ()
main = do
  putStrLn "hello"
  hFlush stdout
