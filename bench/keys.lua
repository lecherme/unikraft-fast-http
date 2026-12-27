-- wrk 脚本：每个线程读入键文件，预先拼好全部请求，随机取。KEYS=键文件，J=线程编号（分片：各 wrk 取不同的键）
local r, n = {}, 0
function init(a)
  local j, i = tonumber(os.getenv("J")), 0
  for l in io.lines(os.getenv("KEYS")) do
    if i % 8 == j or os.getenv("ALLKEYS") then n = n + 1; r[n] = "GET " .. l .. " HTTP/1.1\r\nHost: a\r\n" .. (os.getenv("AE") and "Accept-Encoding: " .. os.getenv("AE") .. "\r\n" or "") .. "\r\n" end
    i = i + 1
  end
  math.randomseed(1000 + j)
end
local random = math.random
function request() return r[random(n)] end
