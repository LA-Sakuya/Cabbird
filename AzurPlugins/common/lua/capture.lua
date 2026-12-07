-- 星结自动捕捉：附近目标 / 指定奇波全图
-- 设计原则与 Kibo 其余 Lua 模组一致：
--   * 只呼叫游戏自身的 C# 介面（CS.*）与协议通道（L_Net），不碰记忆体偏移；
--   * 所有失败都有中文原因，不静默成功；
--   * 状态机由 C++ 每 200ms 驱动一次，本模组不注册定时器、不阻塞主执行绪。
local function G(k) return rawget(_G, k) end
-- 游戏的 store 大多是元表懒载入的，rawget 取不到时才走一次普通的 _G 访问。
-- 不存在的全局名也记下来（30 秒内不再查）：走一次 _G 元表的懒载入很慢（日服没有的 store/弹窗管理器
-- 每次都会重新尝试载入），每 200ms 查一遍会把游戏主线程卡上百毫秒
local cacheG, missG = {}, {}
local function lazyGlobal(k)
  local miss = missG[k]
  if miss then
    local ok, t = pcall(function() return tonumber(CS.UnityEngine.Time.realtimeSinceStartup) end)
    if ok and t and t < miss then return nil end
  end
  local ok, lazy = pcall(function() return _G[k] end)
  if ok and lazy ~= nil then missG[k] = nil; return lazy end
  local okT, t = pcall(function() return tonumber(CS.UnityEngine.Time.realtimeSinceStartup) end)
  missG[k] = (okT and t or 0) + 30
  return nil
end

local function GGC(k)
  local value = cacheG[k]
  if value ~= nil then return value end
  value = rawget(_G, k)
  if value == nil then value = lazyGlobal(k) end
  if value ~= nil then cacheG[k] = value end
  return value
end

local function GG(k)
  local value = rawget(_G, k)
  if value ~= nil then return value end
  return lazyGlobal(k)
end

local S = G("__azur_capture")
if type(S) ~= "table" or S.ver ~= 1 then
  S = {ver = 1}
  rawset(_G, "__azur_capture", S)
end
S.refl = S.refl or {}
S.visited = S.visited or {}
S.log = S.log or {}
S.cooldown = S.cooldown or {}
S.history = S.history or {}
S.stats = S.stats or {attempt = 0, ok = 0, fail = 0, last = ""}

local ELEMENT_ID = 705283724          -- 与 aura 相同的技能元素（真实倍率）
local ARRIVE_RADIUS = 6.0             -- 到达判定
local WEAKEN_INTERVAL = 0.45          -- 打残间隔
local MAX_WEAKEN_HITS = 24
local CAPTURE_KEEP_LOG = 30

local clock_offset = 0

-- 优先用双精度时钟：单精度的 realtimeSinceStartup 在游戏开了几小时后只能精确到毫秒级，
-- 分帧扫描的耗时上限和性能统计都需要更细的时间
local TimeClass, timeDouble
local function now()
  local ok, v = pcall(function()
    if not TimeClass then
      TimeClass = CS.UnityEngine.Time
      timeDouble = pcall(function() return TimeClass.realtimeSinceStartupAsDouble + 0 end)
    end
    if timeDouble then return tonumber(TimeClass.realtimeSinceStartupAsDouble) end
    return tonumber(TimeClass.realtimeSinceStartup)
  end)
  v = ok and v or 0
  return v - clock_offset
end

-- 性能统计：各环节的调用次数、总耗时和最长一次，插件每分钟取走一次写进日志
local function profAdd(label, t0)
  local p = S.prof
  if not p then p = {}; S.prof = p end
  local e = p[label]
  if not e then e = {n = 0, t = 0, max = 0}; p[label] = e end
  local dt = now() - t0
  e.n, e.t = e.n + 1, e.t + dt
  if dt > e.max then e.max = dt end
end

local function profWrap(label, fn)
  return function(...)
    local t0 = now()
    local function done(...) profAdd(label, t0); return ... end
    return done(fn(...))
  end
end

function S.profReport()
  local parts = {}
  for label, e in pairs(S.prof or {}) do
    parts[#parts + 1] = {label = label, t = e.t,
      text = string.format("%s %d x %.2f ms, max %.1f ms", label, e.n, e.n > 0 and e.t / e.n * 1000 or 0, e.max * 1000)}
  end
  table.sort(parts, function(a, b) return a.t > b.t end)
  local out = {}
  for _, part in ipairs(parts) do out[#out + 1] = part.text end
  S.prof = {}
  return table.concat(out, "; ")
end

function S.addClockOffset(seconds)
  clock_offset = clock_offset + (tonumber(seconds) or 0)
  return "ok"
end

local function finite(v)
  return type(v) == "number" and v == v and v ~= math.huge and v ~= -math.huge
end

local function clean(text, limit)
  local s = tostring(text or ""):gsub("[\r\n|]", " ")
  if #s > (limit or 160) then s = s:sub(1, limit or 160) end
  return s
end

local function note(text)
  local stamp = ""
  if os and os.date then stamp = os.date("%H:%M:%S") end
  local row = string.format("%s %s", stamp, clean(text))
  table.insert(S.log, 1, row)
  -- 插件按序号把新增的行转写到 Cabbird 日志（磁盘），这里只留介面显示的最近几行
  S.logSeq = (S.logSeq or 0) + 1
  while #S.log > CAPTURE_KEEP_LOG do table.remove(S.log) end
end

local function num(value, fallback)
  local v = tonumber(value)
  if not v then return fallback end
  return v
end

local function bounded(value, fallback, low, high)
  local v = num(value, fallback)
  if v < low then v = low end
  if v > high then v = high end
  return v
end

local function flag(value)
  if value == true or value == 1 or value == "1" or value == "true" then return true end
  return false
end

local function toNumber(utility, value)
  if type(value) == "number" then return value end
  if value == nil then return nil end
  local ok, r = pcall(function() return utility.GetFloat(value) end)
  if ok and type(r) == "number" then return r end
  return tonumber(value)
end

local function jsonString(value)
  local s = tostring(value or "")
  s = s:gsub("\\", "\\\\"):gsub('"', '\\"'):gsub("[\r\n\t]", " ")
  return '"' .. s .. '"'
end

-- 全域性物件 ---------------------------------------------------------------

local function world() return CS.Lens.Gameplay.Modules.Azur.AzurWorld end
local function bigWorld() return CS.Lens.Gameplay.Modules.BigWorld end
local function entityManager() return bigWorld().EntityManager end
local function catchManager() return world().PetCatchManagerMgr end

local function playerManager()
  for _, getter in ipairs({
    function() return world().PlayerManager end,
    function() return world().PlayerMgr end,
    function() return world().PlayerManagerMgr end,
    function() return world().WorldManager and world().WorldManager.PlayerManager end,
    function() return GG("L_PlayerManager") end,
    function() return CS.Lens.Gameplay.Modules.Azur.AzurWorld.PlayerManager end,
    function() return CS.Lens.Gameplay.Modules.Azur.AzurWorld.PlayerManager.Inst end,
  }) do
    local ok, pm = pcall(getter)
    if ok and pm ~= nil then return pm end
  end
  return nil
end

-- C# 字典（xLua）：先按索引器取，再退回 get_Item
local function dictGet(dict, key)
  if not dict then return nil end
  local value
  pcall(function() value = dict[key] end)
  if value == nil then pcall(function() value = dict:get_Item(key) end) end
  if value == nil then pcall(function() value = dict[tostring(key)] end) end
  return value
end

-- 不同客户端 CanMonsterBeCatch 的引数个数不同（1 参 / 2 参 / 3 参），
-- 这里逐个尝试，任何一个返回布林就采用。
local function tryCatchable(handle, hero)
  local mgr = catchManager()
  if not mgr or not handle then return false end
  local attempts = {
    function() return mgr:CanMonsterBeCatch(handle, hero) end,
    function() return mgr:CanMonsterBeCatch(handle) end,
    function() return mgr:CanMonsterBeCatch(handle, hero, true) end,
    function() return mgr:CanMonsterBeCatch(handle, hero, false) end,
  }
  for _, call in ipairs(attempts) do
    local ok, value = pcall(call)
    if ok and type(value) == "boolean" then return value end
  end
  return false
end
tryCatchable = profWrap("tryCatchable", tryCatchable)

local function kinds()
  local k = bigWorld().EEntityType
  return k
end

local function entityOf(handle)
  if not handle or not handle:IsValid() then return nil end
  local e = handle.entity
  if not e or not e.data then return nil end
  return e, e.data
end

local function playerData()
  local em = entityManager()
  local _, md = entityOf(em.ControllingHeroEntity)
  if not md then _, md = entityOf(em.MainPlayer) end
  return md
end

local function playerPosition()
  local md = playerData()
  if not md then return nil end
  local p = md:GetPosition()
  if not p then return nil end
  return {x = tonumber(p.x) or 0, y = tonumber(p.y) or 0, z = tonumber(p.z) or 0}
end
playerPosition = profWrap("playerPosition", playerPosition)

local function distance(a, b)
  if not a or not b then return math.huge end
  local dx, dy, dz = a.x - b.x, a.y - b.y, a.z - b.z
  return math.sqrt(dx * dx + dy * dy + dz * dz)
end

-- 传送/筛选用水平距离：点位常在地面标记，怪可能在半空，3D 距离会误杀
local function distanceXZ(a, b)
  if not a or not b then return math.huge end
  local dx, dz = a.x - b.x, a.z - b.z
  return math.sqrt(dx * dx + dz * dz)
end

-- 名称解析：与 AF/Elaina 相同的四级回退 -------------------------------
local function monsterName(d)
  local name, source
  local function take(fn, tag)
    if name then return end
    local ok, value = pcall(fn)
    if ok and type(value) == "string" and value ~= "" and value ~= "nil" then
      name = value:gsub("<[^>]*>", "")
      source = tag
    end
  end
  take(function() return d.configName end, "entity")
  take(function() return d.config.name.value end, "config")
  take(function() return d.itemConfig.name.value end, "item_config")
  take(function()
    local tpl = L_GameTpl and L_GameTpl:getMonsterTpl()
    local row = tpl and tpl:getTplById(tonumber(d.configId))
    return row and tpl:getName(row)
  end, "monster_template")
  return name or "", source or "unknown", name ~= nil
end

-- 候选是否还能用：visited 永久排除；tpDone 只排除“又要瞬移过去”的重复传送。
local function entityBlocked(row)
  if not row or not row.uuid then return false end
  local key = "e" .. tostring(row.uuid)
  if S.visited[key] then return true end
  if S.tpDone and S.tpDone[key] and (row.distance or 0) > ARRIVE_RADIUS then return true end
  return false
end

-- 名字精确匹配：以前用"包含"判断，名单里的 浮蝶 会把 小浮蝶 也算进去（夜蝠/小夜蝠 等同理）。
-- 只去掉首尾空白和富文本标记；特殊个体名字前的 ★ 标记（★闪光 等）也去掉再比
local function cleanName(text)
  local out = tostring(text or ""):gsub("<[^>]*>", ""):gsub("^%s+", ""):gsub("%s+$", "")
  return out
end

local function nameIs(name, want)
  if name == nil or want == nil then return false end
  if name == want then return true end
  local a, b = cleanName(name), cleanName(want)
  if a == "" or b == "" then return false end
  if a == b then return true end
  local stripped = a:gsub("^★%S*%s+", "")
  return stripped == b
end

-- 名单匹配按物种 ID（与 Cabbird RarityScan 一样认奇波自身的身份，不认名字）：
-- 插件把名单里的名字经刷新点目录换成物种 ID（S.wantIds / S.killIds）。读得到物种 ID 的奇波只按 ID 判断；
-- 名单里目录不认识的名字、或读不到物种 ID 的奇波，才退回精确名字比较
local function inList(list, ids, name, pet)
  pet = tonumber(pet) or 0
  if pet > 0 and ids and ids[pet] then return true end
  if not name or #list == 0 then return false end
  local byId = S.idNames or {}
  for _, item in ipairs(list) do
    if (pet <= 0 or not byId[item]) and nameIs(name, item) then return true end
  end
  return false
end

-- 捕捉名单里明确点名的（空名单 = 没有）
local function captureListed(name, pet) return inList(S.wanted or {}, S.wantIds, name, pet) end
-- 杀戮名单（S.killWanted，由插件每次 tick 前设定）；同时在捕捉名单里的以捕捉为准
local function killListed(name, pet)
  return inList(S.killWanted or {}, S.killIds, name, pet) and not captureListed(name, pet)
end

-- 指定的奇波名字（为空表示不限制）
local function nameAllowed(name, pet)
  if #(S.wanted or {}) == 0 then return true end
  return captureListed(name, pet)
end

-- 特殊个体判定：闪光(IsFlash) / 异色(ColorfulId) / 特殊值(SpecialValue)
-- 特殊个体（与游戏 EnemyGroupSync/SpecialType 一致）：
--   SpecialTypeParam: 1 异色 / 2 闪光 / 3 闪光异色 / 4 星彩 / 5 闪光星彩
--   SpecialParam>0 或 ColorfulId>0 也算特殊；IsFlash 作为兜底。
-- 名字 ★ 字首（★异色 / ★闪光 / ★闪光异色 / ★星彩 / ★闪光星彩 / ★特殊）
local function starKind(name)
  if not name then return nil end
  local text = tostring(name)
  if text:sub(1, 3) ~= "★" then return nil end
  if text:find("星彩", 1, true) then
    return text:find("闪光", 1, true) and "闪光星彩" or "星彩"
  end
  if text:find("异色", 1, true) then
    return text:find("闪光", 1, true) and "闪光异色" or "异色"
  end
  if text:find("闪光", 1, true) then return "闪光" end
  return "特殊"
end

local SPECIAL_BY_TYPE = {[1]="异色",[2]="闪光",[3]="闪光异色",[4]="星彩",[5]="闪光星彩"}
local function specialKind(d)
  local stype, special, colorful, specialValue, flash = 0, 0, 0, 0, false
  pcall(function() stype = tonumber(d.SpecialTypeParam) or 0 end)
  if stype == 0 then
    pcall(function()
      local raw = d.SpecialTypeParam
      if raw ~= nil then local ok, v = pcall(function() return tonumber(CS.System.Convert.ToInt32(raw)) end); if ok and v then stype = v end end
    end)
  end
  pcall(function() special = tonumber(d.SpecialParam) or 0 end)
  pcall(function() colorful = tonumber(d.ColorfulId) or 0 end)
  pcall(function() specialValue = tonumber(d.SpecialValue) or 0 end)
  pcall(function() flash = d.IsFlash == true end)
  if SPECIAL_BY_TYPE[stype] then return SPECIAL_BY_TYPE[stype] end
  if colorful > 0 then return "异色" end
  if specialValue > 0 then return "星彩" end
  if special > 0 then return "特殊" end
  if flash then return "闪光" end
  return nil
end

local function isMonsterData(d)
  local ok, k = pcall(kinds)
  if ok and k then
    local t = d.entityType
    for _, field in ipairs({"Monster", "KiBoMonster", "KiBoBoss"}) do
      local value = k[field]
      if value ~= nil and t == value then return true end
    end
  end
  -- 列举不可用时退化：按列举字串或实体栏位判断
  local label = tostring(d.entityType or "")
  if label:find("Monster", 1, true) then return true end
  if d.aliveProperty ~= nil and d.configId ~= nil then return true end
  return false
end

local function isBossData(d)
  local k = kinds()
  if d.entityType == k.KiBoBoss then return true end
  local boss = false
  pcall(function() boss = d.IsBoss == true or d.isBoss == true end)
  if boss then return true end
  pcall(function() boss = d.config.isBoss == true end)
  return boss
end

-- 物种 ID：优先 config.petId，退化到敌人表/敌群表推导（野生怪常常没有 config.petId）
-- 第二个返回值：敌人表里查到了这只怪（查到了但 petId 为 0 = 凶兽这类纯敌怪，不是奇波）
local function resolvePetId(d)
  local id, enemyKnown = 0, false
  pcall(function() id = tonumber(d.config and d.config.petId) or 0 end)
  if id <= 0 then pcall(function() id = tonumber(d.petId) or tonumber(d.petID) or tonumber(d.kiboId) or 0 end) end
  local configId = 0
  pcall(function() configId = tonumber(d.configId) or 0 end)
  if id <= 0 and configId > 0 then
    local tables = CS.Azur.Gameplay.Table
    pcall(function()
      local enemy = tables.TDEnemyTable and tables.TDEnemyTable.GetData(configId, false)
      if enemy then
        enemyKnown = true
        id = tonumber(enemy.petId) or tonumber(enemy.petID) or tonumber(enemy.kiboId) or 0
      end
    end)
    if id <= 0 then
      pcall(function()
        local pack = tables.TDEnemyPackTable and tables.TDEnemyPackTable.GetData(configId, false)
        local enemyId = pack and tonumber(pack.enemyId) or 0
        if enemyId > 0 then
          local enemy = tables.TDEnemyTable.GetData(enemyId, false)
          if enemy then
            enemyKnown = true
            id = tonumber(enemy.petId) or tonumber(enemy.petID) or tonumber(enemy.kiboId) or 0
          end
        end
      end)
    end
  end
  return id, enemyKnown and id <= 0
end

-- 稀有种：奇波表 petrare（奇波阶别）8 以上，如 星云伊欧 / 绒心布里尼（9）、阿玛尔蒂亚 / 柯瑞夏（8）。
-- 它们没有闪光/异色/星彩标记，但和特殊个体一样不杀、不放生、优先捕捉
local RARE_MIN = 8
local rareCache = {}
local function petRare(petId)
  petId = tonumber(petId) or 0
  if petId <= 0 then return false end
  local cached = rareCache[petId]
  if cached ~= nil then return cached end
  local rare = false
  pcall(function()
    local row = CS.Azur.Gameplay.Table.TDPetTable.GetData(petId, false)
    rare = row ~= nil and (tonumber(row.petrare) or 0) >= RARE_MIN
  end)
  rareCache[petId] = rare
  return rare
end

-- 图鉴 / 捕捉次数：多来源探测，未知返回 nil ----------------------------
-- infoCount 必须先定义：luaStoreInfo/dexCount 都在它之后使用
local function infoCount(info)
  if info == nil then return nil end
  if type(info) == "number" then return tonumber(info) end
  local candidates = {
    info.obtainCount, info.obtain_count, info.ObtainCount,
    info.reportRewardTimes, info.report_reward_times, info.ReportRewardTimes,
    info.surveyCount, info.survey_count, info.SurveyCount,
    info.catchTimes, info.catch_times, info.CatchTimes,
    info.count, info.num, info.value,
  }
  for _, value in ipairs(candidates) do
    local v = tonumber(value)
    if v and v >= 0 then return v end
  end
  -- 兜底：物件里带 count/times 的数值栏位
  local ok, found = pcall(function()
    for key, value in pairs(info) do
      local name = tostring(key):lower()
      if name:find("count", 1, true) or name:find("times", 1, true) then
        local v = tonumber(value)
        if v and v >= 0 then return v end
      end
    end
    return nil
  end)
  if ok then return found end
  return nil
end


-- 图鉴条目：petCatalog[petId] = {obtainCount, reportRewardTimes, lv, exp, rewardedLv, colors, tasks}
local function catalogEntry(petId)
  if not petId or petId <= 0 then return nil end
  local store = GG("L_CatalogStore")
  if not store then return nil end
  local data
  pcall(function() data = store.data end)
  if data == nil then pcall(function() data = store:getData() end) end
  local catalog
  pcall(function() catalog = data and data.petCatalog end)
  if not catalog then return nil end
  local entry
  pcall(function() entry = catalog[petId] end)
  if entry == nil then pcall(function() entry = catalog[tostring(petId)] end) end
  return entry
end

-- 图鉴计数：L_CatalogStore 是懒载入 store，data 可能是属性/方法/不同键名，
-- 这里逐层尝试，命中即返回（探测里见过 data.petCatalogMap[500097]=3）。
local function catalogMapCount(petId)
  if not petId or petId <= 0 then return nil end
  local store = GG("L_CatalogStore")
  if not store then return nil end
  local data
  pcall(function() data = store.data end)
  if data == nil then pcall(function() data = store.m_data end) end
  if data == nil then pcall(function() data = store:getData() end) end
  if data == nil then return nil end
  for _, field in ipairs({"petCatalogMap", "petCatalog", "catalogMap", "petMap"}) do
    local map
    pcall(function() map = data[field] end)
    if map then
      local value
      pcall(function() value = map[petId] end)
      if value == nil then pcall(function() value = map:get(petId) end) end
      if value == nil then pcall(function() value = map:get_Item(petId) end) end
      if value == nil then pcall(function() value = map[tostring(petId)] end) end
      value = tonumber(value)
      if value then return value, "catalogMap" end
    end
  end
  return nil
end

local function storeFor(className)
  local UI = CS.Lens.Gameplay.UI
  local klass = UI[className]
  if not klass then return nil end
  local ok, store = pcall(function()
    return xlua.get_generic_method(UI.StoreManager, "GetStore")(klass)()
  end)
  return ok and store or nil
end

local function storeApi()
  for _, name in ipairs({"CatalogStore", "PetCatalogStore", "PetHandbookStore", "PetStore", "CollectionHandbookStore", "HandbookStore"}) do
    local store = storeFor(name)
    if store then return store, name end
  end
  return nil
end

-- 游戏自己的 Lua store（部分客户端图鉴资料只在这里）
local function luaStoreInfo(petId)
  -- L_CatalogStore 是游戏里的「图鉴」store（含奇波图鉴）；其余为相容旧命名。
  for _, name in ipairs({"L_CatalogStore", "L_PetHandbookStore", "L_PetStore", "L_CollectionHandbookStore", "L_HandbookStore"}) do
    local store = GG(name)
    if store then
      local info
      pcall(function()
        local data = store.data or store.m_data
        if data and data[petId] then info = data[petId] end
      end)
      if not info then
        for _, method in ipairs({"GetPetCatalogInfo", "getPetCatalogInfo", "GetCatalogInfo", "getCatalogInfo",
                                 "getPetInfo", "GetPetInfo", "getInfo", "GetInfo", "getHandbookInfo"}) do
          pcall(function() info = store[method](store, petId) end)
          if info then break end
        end
      end
      local v = infoCount(info)
      if v then return v, name end
    end
  end
  return nil
end

-- 返回 count, source；count 为 nil 表示无法判定。结果按 petId 快取 60 秒。
local function dexCount(petId, handle)
  local key = petId and petId > 0 and ("p" .. tostring(petId)) or nil
  local cache = S.dexCache
  local cached = key and cache and cache[key]
  local t = now()
  if cached and t < cached.at then return cached.value, cached.source end
  local value, source
  if petId and petId > 0 then
    -- 真实的「已捕捉次数」在 petCatalog[petId].obtainCount（实测 7），
    -- reportRewardTimes 是已领奖次数，lv 是图鉴等级，三者不能混用。
    -- 与 KiboProbe 同源：PlayerManager.m_PetHandBookInfoDic[petId]
    do
      local pm = playerManager()
      local dict
      if pm then pcall(function() dict = pm.m_PetHandBookInfoDic end) end
      local info = dict and dictGet(dict, petId)
      if info then
        local obtain = tonumber(info.obtainCount)
        if obtain then value, source = obtain, "PetHandBookInfoDic" end
      end
    end
    local entry = catalogEntry(petId)
    if entry then
      local obtain = tonumber(entry.obtainCount)
      if not obtain then pcall(function() obtain = tonumber(entry.obtain_count) end) end
      if obtain then
        value, source = obtain, "petCatalog.obtainCount"
      end
    end
    if not value then value, source = luaStoreInfo(petId) end
    if value then
      if key then S.dexCache = S.dexCache or {}; S.dexCache[key] = {value = value, at = t + 300, source = source} end
      return value, source
    end
    local store = storeApi()
    if store then
      local names = {"getPetInfo", "GetPetInfo", "getInfo", "GetInfo"}
      for _, method in ipairs(names) do
        local ok, info = pcall(function() return store[method](store, petId) end)
        if ok and info then
          local counted = infoCount(info)
          if counted then value, source = counted, "handbook"; break end
        end
      end
    end
  end
  if value == nil and handle then
    local mgr = catchManager()
    if mgr then
      local ok, counted = pcall(function() return mgr.GetTargetMonsterEntityHistoryCatchNum(mgr, handle) end)
      counted = ok and tonumber(counted) or nil
      if counted then value, source = counted, "history" end
    end
  end
  if key then
    -- 查不到的也缓存 30 秒：否则每次扫描都要把所有回退来源（多个 store、泛型方法）重新试一遍
    S.dexCache = S.dexCache or {}
    S.dexCache[key] = {value = value, at = t + (value ~= nil and 300 or 30), source = source or "unknown"}
  end
  return value, source or "unknown"
end
dexCount = profWrap("dexCount", dexCount)

-- 目标扫描 ---------------------------------------------------------------

-- Azur: monsters never captured, killed or waited for (宝箱怪 ミミック, species 500602 / enemy 310670).
local BLOCKED_PETS, BLOCKED_CONFIGS, BLOCKED_NAMES = {[500602] = true}, {[310670] = true}, {"ミミック", "宝箱怪"}
local function blockedMonster(pet, config, name)
  if BLOCKED_PETS[tonumber(pet) or 0] or BLOCKED_CONFIGS[tonumber(config) or 0] then return true end
  local text = tostring(name or "")
  for _, item in ipairs(BLOCKED_NAMES) do
    if text:find(item, 1, true) then return true end
  end
  return false
end

-- 实体的固定属性（名字、物种、配置、是否屏蔽）在实体存在期间不会变，按实体 id + UUID 缓存，
-- 扫描时不用每遍都对同一只怪做一串反射；换图时随 flagsCache 一起清空
local function entityStatic(id, d)
  S.staticCache = S.staticCache or {}
  local uuid = tostring(d.UUID)
  local info = S.staticCache[id]
  if info and info.uuid == uuid then return info end
  local name, source, known = monsterName(d)
  local petId, beast = resolvePetId(d)
  local configId = 0
  pcall(function() configId = tonumber(d.configId) or 0 end)
  info = {uuid = uuid, name = name, source = source, known = known, pet_id = petId, beast = beast,
          rare = petRare(petId), blocked = blockedMonster(petId, configId, name)}
  S.staticCache[id] = info
  return info
end
entityStatic = profWrap("entityStatic", entityStatic)

-- 已经死了但实体还没消失的怪（死亡动画期间血量为 0，状态是 OverHurt/Dying/Dead）：
-- 扫描时直接跳过，不再被当成击杀或捕捉目标
local function entityDead(d, id)
  local dead = false
  pcall(function()
    local alive = bigWorld().EEntityAliveState
    local st = d.aliveState
    dead = st == alive.OverHurt or st == alive.Dying or st == alive.Dead
  end)
  if not dead and id then pcall(function() dead = entityManager().IsEntityDead(id) == true end) end
  return dead
end

-- 扫描结果可能是一两秒前的：选击杀目标前再确认一次它还活着、还是同一只
local function rowStillAlive(row)
  local ok, alive = pcall(function()
    local _, d = entityOf(entityManager().GetEntity(row.entity_id))
    if not d or tostring(d.UUID) ~= tostring(row.uuid) then return false end
    local hp = tonumber(d.aliveProperty.hp) or 0
    local total = tonumber(d.aliveProperty.TotalHp) or 0
    if hp <= 0 and total > 0 then return false end
    return not entityDead(d, row.entity_id)
  end)
  return ok and alive == true
end

local function rowFromHandle(handle, origin, trusted, e, d, pos)
  if not d then e, d = entityOf(handle) end
  if not e or not d then return nil end
  if not trusted and not isMonsterData(d) then return nil end
  local id = tonumber(d.entityId)
  if not id or id <= 0 then return nil end
  if not pos then
    local p = d:GetPosition()
    if not p then return nil end
    pos = {x = tonumber(p.x) or 0, y = tonumber(p.y) or 0, z = tonumber(p.z) or 0}
  end
  local info = entityStatic(id, d)
  if info.blocked then return nil end
  local name, source, known = info.name, info.source, info.known
  -- 属性只查一次：同一实体 30 秒内复用（闪光/BOSS/可捕捉都是实体自身的属性，
  -- 不会每帧变化；换图或实体过载后由 world 变化统一清空）。
  S.flagsCache = S.flagsCache or {}
  local flags = S.flagsCache[id]
  local tNow = now()
  local special, catchable, boss
  if flags and (tNow - flags.at) < 30 then
    special, catchable, boss = flags.special, flags.catchable, flags.boss
  else
    special = specialKind(d) or starKind(name) or (S.forcedSpecial and S.forcedSpecial[id])
      or (info.rare and "稀有种") or nil
    catchable = tryCatchable(handle, entityManager().ControllingHeroEntity)
    boss = isBossData(d)
    S.flagsCache[id] = {special = special, catchable = catchable, boss = boss, at = tNow}
  end
  local petId = info.pet_id
  -- 只有可捕捉（或需要打残的 BOSS）才查图鉴次数，避免每轮对全部实体做反射。
  local count, countSource   -- 图鉴延后到 scanNear 里只对最近几个补查
  local hp, totalHp = 0, 0
  pcall(function()
    local ap = d.aliveProperty
    hp = tonumber(ap.hp) or tonumber(ap.Hp) or 0
    totalHp = tonumber(ap.TotalHp) or tonumber(ap.totalHp) or 0
  end)
  if (hp <= 0 and totalHp > 0) or entityDead(d, id) then return nil end
  return {
    entity_id = id,
    uuid = info.uuid,
    name = name,
    name_known = known,
    name_source = source,
    pet_id = petId,
    boss = boss,
    special = special,
    catchable = catchable,
    beast = info.beast and not catchable,   -- 凶兽：游戏也说不能星结的纯敌怪，任何模式都不抓
    dex = count,
    dex_source = countSource,
    hp = hp,
    total_hp = totalHp,
    x = pos.x, y = pos.y, z = pos.z,
    distance = distance(origin, pos),
  }
end
rowFromHandle = profWrap("rowFromHandle", rowFromHandle)

local worldId
local function scanNear(radius)
  S.scanCache = S.scanCache or {}
  local cached = S.scanCache
  local t0 = now()
  local city = worldId()
  if cached.world ~= city then S.scanJob, S.scanCache = nil, {world=city}; cached = S.scanCache end
  if not S.scanJob and cached.at and (t0 - cached.at) < 2 and (cached.radius or 0) >= radius then
    return cached.rows, nil
  end
  local origin = playerPosition()
  if not origin then S.scanJob, S.scanCache = nil, {}; return {}, "尚未进入大世界" end
  local job = S.scanJob
  if job and (job.world ~= city or job.radius < radius or distance(origin, job.origin) > math.max(10, radius * 0.5)) then
    job, S.scanJob, S.scanCache = nil, nil, {world=city}
    cached = S.scanCache
  end
  if not job then
    local em, list, trusted = entityManager(), nil, false
    pcall(function() list = em.GetAllMonsters() end)
    if list then trusted = true else pcall(function() list = em.GetAllEntities() end) end
    if not list then return {}, "实体表不可用" end
    job = {list=list, index=0, rows={}, seen={}, world=city, radius=radius, origin=origin, trusted=trusted}
    S.scanJob = job
  end
  local list, trusted = job.list, job.trusted
  local count = tonumber(list.Count) or 0
  if count < 0 or count > 100000 then S.scanJob = nil; return {}, "实体数量异常" end
  local rows, handled, budget = job.rows, 0, 4
  while job.index < count and handled < 16 and budget > 0 do
    if handled > 0 and now() - t0 >= (S.scanBudget or 0.0015) then break end
    local i = job.index
    job.index, handled = i + 1, handled + 1
    pcall(function()
      -- 先做便宜的座标距离过滤，再进入昂贵的栏位反射（闪光/BOSS/可捕捉/图鉴）
      local near, e, d, pos = false, nil, nil, nil
      pcall(function()
        e, d = entityOf(list[i])
        if e and d then
          local p = d:GetPosition()
          if p then
            pos = {x = tonumber(p.x) or 0, y = tonumber(p.y) or 0, z = tonumber(p.z) or 0}
            near = distance(origin, pos) <= radius
          end
        end
      end)
      if near and budget > 0 then
        budget = budget - 1
        local row = rowFromHandle(list[i], origin, trusted, e, d, pos)
        if row and row.distance <= radius and not job.seen[row.entity_id] then
          job.seen[row.entity_id] = true
          rows[#rows + 1] = row
        end
      end
    end)
  end
  table.sort(rows, function(a, b) return a.distance < b.distance end)
  if job.index < count then
    return cached.rows or rows, nil
  end
  while #rows > 80 do table.remove(rows) end
  -- 图鉴次数：最近 10 个无条件查询；更远的只有在“搜寻/到达半径”内才查，
  -- 其余留空（列表显示 ?），避免对整屏实体做托管查询。
  local radiusLimit = S.radius or 30
  for index, row in ipairs(rows) do
    if index > 10 and (row.distance or 0) > radiusLimit then
      row.dex, row.dex_source = nil, "trimmed"
    elseif row.dex == nil and row.pet_id and row.pet_id > 0 then
      local handle
      pcall(function() handle = entityManager().GetEntity(row.entity_id) end)
      row.dex, row.dex_source = dexCount(row.pet_id, handle)
    end
  end
  S.scanCache = {at=now(), radius=radius, rows=rows, world=city}
  S.scanJob = nil
  return rows, nil
end
scanNear = profWrap("scanNear", scanNear)

-- 记录点模式专用的分帧完整扫描。每次调用最多花约 3ms，扫完一整遍才返回结果（rows, 本遍开始时间），
-- 没扫完返回 nil。跳站、补投等判断只用完整的一遍：增量扫描的半张列表会把已载入的奇波当成没有；
-- 而一次扫完全部实体又会在游戏主线程里卡帧
-- 每次调用的预算（S.scanBudget）和两遍之间的间隔（S.scanGap）都由插件设置传入，设备慢时调低预算、调大间隔
local function spotScanStep(radius)
  local origin = playerPosition()
  if not origin then S.spotScanJob = nil; return nil end
  local job = S.spotScanJob
  if job and (job.radius ~= radius or distance(origin, job.origin) > 10) then job = nil end
  if not job then
    if now() < (S.spotScanNext or 0) then return nil end
    local em, list, trusted = entityManager(), nil, false
    pcall(function() list = em.GetAllMonsters() end)
    if list then trusted = true else pcall(function() list = em.GetAllEntities() end) end
    if not list then return nil end
    job = {list = list, count = math.min(tonumber(list.Count) or 0, 5000), index = 0, rows = {}, seen = {},
           origin = origin, radius = radius, trusted = trusted, started = now()}
    S.spotScanJob = job
  end
  local t0 = now()
  local list = job.list
  while job.index < job.count do
    local i = job.index
    job.index = i + 1
    pcall(function()
      local e, d = entityOf(list[i])
      if not d then return end
      local p = d:GetPosition()
      if not p then return end
      local pos = {x = tonumber(p.x) or 0, y = tonumber(p.y) or 0, z = tonumber(p.z) or 0}
      if distance(job.origin, pos) > radius then return end
      local row = rowFromHandle(list[i], job.origin, job.trusted, e, d, pos)
      if row and row.distance <= radius and not job.seen[row.entity_id] then
        job.seen[row.entity_id] = true
        job.rows[#job.rows + 1] = row
      end
    end)
    if job.index % 4 == 0 and now() - t0 >= (S.scanBudget or 0.002) then return nil end
  end
  S.spotScanJob = nil
  S.spotScanNext = now() + (S.scanGap or 0.5)
  table.sort(job.rows, function(a, b) return a.distance < b.distance end)
  -- 运行中的介面列表直接用这一遍的结果，快照不再另外扫描
  S.uiRows = job.rows
  return job.rows, job.started
end
spotScanStep = profWrap("spotScanStep", spotScanStep)

-- 站点上有没有值得停留的目标：名单奇波、闪光/特殊个体、名字未知的怪物
local function rowIsTarget(row)
  return not row.name_known or row.special or captureListed(row.name, row.pet_id) or killListed(row.name, row.pet_id)
end

local function rowAlive(row)
  return (tonumber(row.hp) or 0) > 0 or (tonumber(row.total_hp) or 0) <= 0
end

-- 日志用：附近怪物的名字（最多 6 个），跳站时写进日志方便排查
local function rowNames(rows)
  local names = {}
  for i, row in ipairs(rows or {}) do
    if i > 6 then names[#names + 1] = "…"; break end
    names[#names + 1] = tostring(row.name or "?")
  end
  if #names == 0 then return "无" end
  return table.concat(names, "、")
end

-- 全图刷新点（静态地图物件） -------------------------------------------
worldId = function()
  local w = world()
  local city = 0
  pcall(function() city = tonumber(w.Instance.CurWorldId) or 0 end)
  if city <= 0 then pcall(function() city = tonumber(w.CurWorldId) or 0 end) end
  return city
end

local function mapService()
  local w = world()
  local service = nil
  pcall(function() service = w.service end)
  if not service then return nil end
  local map = nil
  pcall(function() map = service.map end)
  return map
end

local function typeOfName(name)
  local ok, value = pcall(function() return bigWorld().EWorldObjectType[name] end)
  if ok and value ~= nil then return value end
  return nil
end

-- 全图点位：由 C++ 从既有「大世界收集 / 全图扫描」资料注入。
-- 行格式 name|x|y|z|id|source，id<0 表示当前已载入的活体奇波（-entityId）。
local function parsePoints(text)
  local rows = {}
  for line in tostring(text or ""):gmatch("[^\n]+") do
    local name, x, y, z, id, source, pet, kind = line:match("^([^|]*)|([^|]*)|([^|]*)|([^|]*)|([^|]*)|([^|]*)|([^|]*)|([^|]*)$")
    if not name then
      name, x, y, z, id, source = line:match("^([^|]*)|([^|]*)|([^|]*)|([^|]*)|([^|]*)|([^|]*)$")
    end
    if name and #name > 0 then
      local px, py, pz = tonumber(x), tonumber(y), tonumber(z)
      if px and py and pz and finite(px) and finite(py) and finite(pz) then
        rows[#rows + 1] = {
          name = name, x = px, y = py, z = pz,
          object_id = tonumber(id) or 0, source = source or "",
          pet = tonumber(pet) or 0, kind = kind or "",
        }
      end
    end
  end
  return rows
end
parsePoints = profWrap("parsePoints", parsePoints)

local function pointKey(row)
  return "p:" .. tostring(row.object_id or 0)
end

-- 最近且未访问的点位；wanted 为空表示任意奇波。
local function pickPoint(wanted, origin, minDistance, staticOnly)
  local liveBest, liveDistance
  local staticBest, staticDistance
  local liveCount, staticCount = 0, 0
  -- 名字先做成集合，每个点位只查一次（点位有上千个，逐个名字比较会卡上百毫秒）
  local wantSet
  if #wanted > 0 then
    wantSet = {}
    for _, want in ipairs(wanted) do wantSet[cleanName(want)] = true end
  end
  for _, row in ipairs(S.points or {}) do
    if not S.visited[pointKey(row)] then
      local match = true
      if wantSet then
        if not row.cleanName then row.cleanName = cleanName(row.name) end
        match = wantSet[row.cleanName] == true
      end
      if match then
        row.distance = distance(origin, row)
        if minDistance and row.distance < minDistance then match = false end
        local isLive = (row.source == "live_entity") or (tonumber(row.object_id) or 0) < 0
        if staticOnly and isLive then match = false end
        if isLive then
          liveCount = liveCount + 1
          if not liveDistance or row.distance < liveDistance then liveBest, liveDistance = row, row.distance end
        else
          staticCount = staticCount + 1
          if not staticDistance or row.distance < staticDistance then staticBest, staticDistance = row, row.distance end
        end
      end
    end
  end
  S.pointStats = {live = liveCount, placed = staticCount}
  return liveBest or staticBest
end
pickPoint = profWrap("pickPoint", pickPoint)

-- 打残：复用真实伤害元素（BOSS 只能打残，不能捕捉） -------------------
local function structArgument(parameterType)
  local ok, v = pcall(function() return parameterType:GetField("s_default", 80):GetValue(nil) end)
  if ok and v ~= nil then return v end
  return CS.System.Array.CreateInstance(parameterType, 1)[0]
end

local function parseElement(element, config, verify, refl)
  if not refl.parseReady then
    local methods = element:GetType():GetMethods(60)
    for i = 0, methods.Length - 1 do
      local c = methods[i]
      if tostring(c.Name) == "Parse" then
        local n = c:GetParameters().Length
        if n == 3 then refl.parseCurrent = c
        elseif n == 4 and not refl.parseLegacy then refl.parseLegacy = c end
      end
    end
    if refl.parseCurrent then
      local ok, pt = pcall(function() return refl.parseCurrent:GetParameters()[1].ParameterType end)
      if ok and pt then
        local built, v = pcall(structArgument, pt)
        if built then refl.parseArg1 = v; refl.hasParseArg1 = true end
      end
    end
    refl.parseReady = true
  end
  local flags = CS.System.Reflection.BindingFlags.Default
  local cur = refl.parseCurrent
  if cur then
    local args = CS.System.Array.CreateInstance(typeof(CS.System.Object), 3)
    args[0] = config; args[2] = verify
    if refl.hasParseArg1 then args[1] = refl.parseArg1 end
    local ok = pcall(function() return cur:Invoke(element, flags, nil, args, nil) end)
    if ok then return end
    args[1] = nil
    cur:Invoke(element, flags, nil, args, nil)
    return
  end
  local legacy = assert(refl.parseLegacy, "伤害元素 Parse 介面缺失")
  local args = CS.System.Array.CreateInstance(typeof(CS.System.Object), 4)
  args[0] = config; args[3] = verify
  local skill = CS.System.Array.CreateInstance(typeof(CS.System.Int32), 1); skill[0] = 0
  CS.System.Array.Copy(skill, 0, args, 1, 1)
  local src = CS.System.Array.CreateInstance(typeof(CS.System.UInt64), 1); src[0] = 0
  CS.System.Array.Copy(src, 0, args, 2, 1)
  legacy:Invoke(element, flags, nil, args, nil)
end

local function hitOnce(handle, me, md, refl, opOffset)
  local BW = bigWorld()
  local pool = CS.Lens.Framework.ClassManager
  local config = refl.skillConfig or BW.SkillConfigManager.GetElement(ELEMENT_ID)
  if not (config and config.isValid) then error("技能元素不可用") end
  refl.skillConfig = config
  local damageElemType = refl.damageElemType or typeof(BW.DamageElement)
  refl.damageElemType = damageElemType
  local defaultCollision = refl.defaultCollision or BW.AddElementStruct.DEFAULT.collisionInfo
  refl.defaultCollision = defaultCollision
  local gmVerifyType = CS.Protocal.Cs.SkillVerifyType.SkillVerifyTypeGM
  local TimeUtility = CS.Azur.Gameplay.Core.Misc.TimeUtility

  local element = assert(pool.Get(damageElemType), "伤害元素池为空")
  local handedOff = false
  local ok, err = pcall(function()
    element.isRemote = false
    element.RemoveWhenSwitchClient = false
    element.uniqueId = 0
    element.parentUniqueId = 0
    element:SetExecutor(me, handle, me, nil)
    local verify = CS.CustomBattleVerifyInfo()
    verify.skillVerifyType = gmVerifyType
    verify.opTime = math.floor(TimeUtility.NowMillisecond) + (opOffset or 0)
    parseElement(element, config, verify, refl)
    element.numberLayers = 1
    element:SetCurrentCollisionInfo(defaultCollision)
    handedOff = true
    handle.entity:Execute(element)
  end)
  if not handedOff then pcall(function() pool.Free(element) end) end
  if not ok then error(err) end
end
hitOnce = profWrap("hitOnce", hitOnce)

-- 秒杀指定实体：每 tick 连打 S.killHits 段（与杀戮光环相同的真实伤害，每段都由服务器结算），
-- 血量为 0 或实体消失即完成；连续 30 轮打不死就放弃
local function killStep()
  local job = S.killing
  if not job then return nil end
  job.rounds = (job.rounds or 0) + 1
  if job.rounds > 30 then S.killing = nil; return "giveup" end
  local handle
  pcall(function() handle = entityManager().GetEntity(job.entity_id) end)
  if not handle then S.killing = nil; return "gone" end
  local _, d = entityOf(handle)
  if not d then S.killing = nil; return "gone" end
  if specialKind(d) or starKind(job.name) then
    S.killing = nil          -- 特殊个体永不秒杀
    return "skipped"
  end
  local hp = 0
  pcall(function() hp = tonumber(d.aliveProperty.hp) or 0 end)
  if hp <= 0 or entityDead(d, job.entity_id) then
    S.killing = nil
    -- 一段都还没打就已经死了（排队期间被别的伤害打死）：不算本插件的击杀，也不写日志
    return job.tries > 0 and "dead" or "skipped"
  end
  local me = entityManager().ControllingHeroEntity
  local burst = math.max(1, math.min(64, math.floor(tonumber(S.killHits) or 3)))
  local hp2 = hp
  for k = 1, burst do
    if k > 1 then
      pcall(function() hp2 = tonumber(d.aliveProperty.hp) or 0 end)
      if hp2 <= 0 then break end
    end
    job.tries = job.tries + 1
    local ok, err = pcall(hitOnce, handle, me, d, S.refl, k - 1)
    if not ok then
      S.killError = tostring(err)
      note("秒杀失败：" .. tostring(err))
      S.killing = nil
      return "failed"
    end
  end
  pcall(function() hp2 = tonumber(d.aliveProperty.hp) or 0 end)
  if hp2 <= 0 then S.killing = nil; return "dead" end
  if job.rounds % 5 == 0 then
    note(string.format("秒杀 %s：第 %d 轮（共 %d 段），HP %d", tostring(job.name or ""), job.rounds, job.tries, hp2))
  end
  return "hitting"
end
killStep = profWrap("killStep", killStep)

local function hpPercent(d, MFU)
  local ap = d and d.aliveProperty
  if not ap then return nil end
  local hp = tonumber(ap.hp)
  local total = tonumber(ap.TotalHp) or tonumber(ap.totalHp)
  if type(hp) ~= "number" then hp = toNumber(MFU, ap.hp) end
  if type(total) ~= "number" then total = toNumber(MFU, ap.TotalHp) end
  if not hp or not total or total <= 0 then return nil end
  return hp / total * 100, hp, total
end

-- 把表/物件的前若干个栏位拼成 k=v,k=v（用于探测真实栏位名）
local function dumpFields(value, limit)
  local parts = {}
  if value == nil then return "nil" end
  pcall(function()
    for key, field in pairs(value) do
      if #parts >= (limit or 12) then break end
      local ok, text = pcall(tostring, field)
      parts[#parts + 1] = tostring(key) .. "=" .. (ok and text or "?")
    end
  end)
  if #parts == 0 then
    -- 使用者资料物件：按常见栏位名试读
    for _, name in ipairs({"lv", "level", "obtainCount", "obtain_count", "catchTimes", "count", "num", "exp", "reportRewardTimes", "surveyCount"}) do
      local ok, v = pcall(function() return value[name] end)
      if ok and v ~= nil then parts[#parts + 1] = name .. "=" .. tostring(v) end
    end
  end
  return #parts > 0 and table.concat(parts, ",") or "empty"
end

-- LangString / 普通字串统一转文字
local function langText(value)
  if value == nil then return nil end
  if type(value) == "string" then return #value > 0 and value or nil end
  local ok, text = pcall(function() return value.value end)
  if ok and type(text) == "string" and #text > 0 then return text end
  local ok2, text2 = pcall(function() return value.Value end)
  if ok2 and type(text2) == "string" and #text2 > 0 then return text2 end
  return nil
end

-- 道具中文名：多来源探测并快取
-- 道具名查询会触发游戏弹窗（不存在物品型别），暂时停用，统一显示“星结卡<ID>”
local CARD_NAMES = {
  [1000001] = "普通的星结卡",
  [1000002] = "奇特的星结卡",
  [1000003] = "珍贵的星结卡",
  [1000004] = "闪耀的星结卡",
  [1000005] = "鎏光的星结卡",
  [1000006] = "卓然的星结卡",
  [1000007] = "精美的星结卡",
  [1000008] = "出众的星结卡",
  [1000091] = "幻彩的星结卡",
}
local function itemName(id)
  return CARD_NAMES[tonumber(id) or 0] or ""
end

-- 清点背包里的星结卡：先读背包容器，退化到按已知 ID 区间逐个查询。
local function pushBall(list, id, count)
  id, count = tonumber(id) or 0, tonumber(count) or 0
  if id <= 0 or count <= 0 then return end
  for _, row in ipairs(list) do
    if row.id == id then
      if count > row.count then row.count = count end
      return
    end
  end
  list[#list + 1] = {id = id, count = count, name = itemName(id)}
end

local function ballInventory()
  S.ballCache = S.ballCache or {}
  local tNow = now()
  if S.ballCache.at and (tNow - S.ballCache.at) < 30 and S.ballCache.list then
    return S.ballCache.list
  end
  local list = {}
  local bag = world() and world().BagMgr
  if bag then
    pcall(function()
      local dict = bag.m_items or bag.m_itemDic or bag.items
      if dict and dict.GetEnumerator then
        local it = dict:GetEnumerator()
        while it:MoveNext() do
          local entry = it.Current
          if entry then
            local id = tonumber(entry.Key) or tonumber(entry.value and entry.value.configId)
            local count = tonumber(entry.Value)
            if type(count) ~= "number" and entry.value then
              count = tonumber(entry.value.count) or tonumber(entry.value.num)
            end
            pushBall(list, id, count)
          end
        end
        if it.Dispose then pcall(function() it:Dispose() end) end
      end
    end)
    if #list == 0 then
      if S.cardProbe then
        -- 只刷新之前确认存在的卡，避免再次探测未知 ID 触发游戏提示。
        for _, row in ipairs(S.cardProbe) do
          local ok, count = pcall(function() return bag:getItemNumByItemId(row.id) end)
          if ok then row.count = tonumber(count) or 0 end
          pushBall(list, row.id, row.count)
        end
      else
        -- 先查已知区间（每会话只查一次，结果快取）；卡名查询已停用，不会再触发弹窗。
        -- 只查游戏里真实存在的星结卡（道具表里只有 1000001～1000009 和 1000091）：
        -- 查不存在的道具 ID 会让游戏弹出「不存在的物品类型」
        local ids, seenIds = {}, {}
        for _, id in ipairs({1000001, 1000002, 1000003, 1000004, 1000005, 1000006, 1000007, 1000008, 1000009, 1000091}) do
          ids[#ids + 1] = id; seenIds[id] = true
        end
        for id in pairs(S.allowBalls or {}) do
          if not seenIds[id] then seenIds[id] = true; ids[#ids + 1] = id end
        end
        local manual = tonumber(S.ballOverride) or 0
        if manual > 0 and not seenIds[manual] then ids[#ids + 1] = manual end
        table.sort(ids)
        S.cardProbe = {}
        for _, id in ipairs(ids) do
          local n = 0
          pcall(function() n = tonumber(bag:getItemNumByItemId(id)) or 0 end)
          if n > 0 then
            pushBall(list, id, n)
            S.cardProbe[#S.cardProbe + 1] = {id = id, count = n, name = ""}
          end
        end
      end
    end
  end
  table.sort(list, function(a, b) return a.id < b.id end)
  S.ballCache.at = tNow
  S.ballCache.list = list
  return list
end
ballInventory = profWrap("ballInventory", ballInventory)

-- 捕捉成功率：不同客户端方法名不同，逐个尝试；返回百分比或 nil

-- 选卡：手动指定 > 游戏当前选中 > 登录档里上次使用的卡
local function ballAllowed(id)
  if S.allowAllBalls then return true end
  return (S.allowBalls and S.allowBalls[id]) == true
end

-- 选卡顺序：手动（且被允许）→ 游戏当前（且被允许）→ 允许列表里数量最多的 → 登录档兜底
local function pickBall()
  local override = tonumber(S.ballOverride) or 0
  if override > 0 and ballAllowed(override) then return override, "manual" end
  local mgr = catchManager()
  if mgr then
    local current = 0
    pcall(function() current = tonumber(mgr:GetCurrentCatchBallId()) or 0 end)
    if current > 0 and ballAllowed(current) then return current, "current" end
  end
  local best, bestCount
  for _, row in ipairs(ballInventory()) do
    if ballAllowed(row.id) then
      if not bestCount or row.count > bestCount then best, bestCount = row.id, row.count end
    end
  end
  if best then return best, "allowed" end
  local fallback = tonumber(S.ballFallback) or 0
  if fallback > 0 and ballAllowed(fallback) then return fallback, "registry" end
  return 0, "blocked"
end
pickBall = profWrap("pickBall", pickBall)

-- 捕捉协议（申请卡 → 提交捕获 → 确认结算，失败退卡） -------------------
local function captureState()
  S.cap = S.cap or {stage = "idle"}
  return S.cap
end

local function netApi()
  local L = GG("L_Net")
  if L and L.sendMessage then return L end
  return nil
end

local function send(id, label, payload, callback)
  local net = netApi()
  if not net then return false, "游戏协议通道不可用" end
  local ok, err = pcall(function()
    net:sendMessage(id, payload, callback, nil, {isMask = false})
  end)
  if not ok then return false, tostring(err) end
  note(label .. "：" .. tostring(id))
  return true
end

local function protoIds()
  local ok, ids = pcall(require, "proto.MsgGenCode")
  if not ok or not ids then return nil, "协议表不可用" end
  return ids
end

local function handleOf(row)
  if not row or not row.entity_id then return nil end
  local ok, h = pcall(function() return entityManager().GetEntity(row.entity_id) end)
  return ok and h or nil
end

local function beginCapture(row, waitSeconds)
  local cap = captureState()
  if cap.stage ~= "idle" and cap.stage ~= "done" and cap.stage ~= "failed" then
    return false, "上一次捕捉尚未结束"
  end
  if not row or not row.uuid then return false, "目标无效" end
  local ids, idError = protoIds()
  if not ids then return false, idError end
  if ids.CSProtoCatchPetCard ~= 11223 or ids.CSProtoCatchPet ~= 10714 or ids.CSProtoCatchPetPlayOver ~= 11224 then
    return false, "星结协议版本不匹配"
  end
  local mgr = catchManager()
  if not mgr then return false, "星结管理器不可用" end
  local ball, ballSource = pickBall()
  if not ball or ball <= 0 then
    if S.allowAllBalls == false then
      return false, "没有可用的星结卡（允许列表里数量都是 0，或手动卡不在允许列表）"
    end
    return false, "未取到星结卡 ID（可在捕捉页手动填写卡 ID）"
  end
  cap.ball_source = ballSource
  local bag = world().BagMgr
  if bag then
    local have = 0
    pcall(function() have = tonumber(bag:getItemNumByItemId(ball)) or 0 end)
    if have <= 0 then return false, "当前星结道具数量不足" end
    cap.ball_count = have
  end
  local petStore = G("L_PetStore")
  if petStore and petStore.checkPetBoxCanAdd then
    local canAdd = true
    pcall(function() canAdd = petStore:checkPetBoxCanAdd() == true end)
    if not canAdd then note("奇波仓库可能已满，仍尝试提交") end
  end
  local uuid = tonumber(row.uuid)
  if not uuid or math.type(uuid) ~= "integer" or tostring(uuid) ~= row.uuid then
    return false, "目标 UUID 无法无损转换为协议整数"
  end
  local rt = nil
  pcall(function() rt = mgr:GetRealTimePetCatchInstance() end)
  if rt then
    local active = false
    pcall(function() active = rt.IsActive == true end)
    if active then pcall(function() rt:Exit(false) end) end
  end

  S.stats = S.stats or {attempt = 0, ok = 0, fail = 0, last = ""}
  S.stats.attempt = (S.stats.attempt or 0) + 1
  note(string.format("尝试捕捉 %s dex=%s 距离=%.1fm", tostring(row.name or "?"), tostring(row.dex), tonumber(row.distance) or 0))
  local freshBefore = dexCount(tonumber(row.pet_id) or 0, handleOf(row))
  cap.dex_before = freshBefore or tonumber(row.dex) or 0
  cap.ball_name = itemName(ball)
  cap.stage = "card"
  cap.uuid = uuid
  cap.ball = ball
  cap.key = nil
  cap.deadline = now() + bounded(waitSeconds, 12, 1, 30)
  cap.row = row
  local ok, err = send(ids.CSProtoCatchPetCard, "申请星结卡",
    {client_param = uuid, item_id = ball, is_create = true},
    function(rsp, code)
      if cap.stage ~= "card" then return end
      local c = tonumber(code) or 0
      if c ~= 0 then cap.stage = "failed"; cap.error = "申请星结卡被拒绝（" .. c .. "）"; return end
      if type(rsp) ~= "table" then cap.stage = "failed"; cap.error = "申请星结卡回包为空"; return end
      local key = tonumber(rsp.catch_key)
      if not key or key <= 0 then cap.stage = "failed"; cap.error = "伺服器未返回有效星结卡凭据"; return end
      cap.key = key
      cap.stage = "pet"
      cap.deadline = now() + bounded(waitSeconds, 12, 1, 30)
      local em = entityManager()
      local h = em.GetEntity(row.entity_id)
      local _, d = entityOf(h)
      if not d or tostring(d.UUID) ~= row.uuid then
        -- 实体已变化：退还星结卡，避免白扣道具
        cap.stage = "refund"
        send(ids.CSProtoCatchPetCard, "归还未使用星结卡",
          {client_param = uuid, item_id = ball, is_create = false, catch_key = key},
          function() cap.stage = "failed"; cap.error = "目标已离开，星结卡已归还" end)
        return
      end
      local p = d:GetPosition()
      local payload = {
        tar_id = uuid, item_id = ball, catch_key = key,
        day_weather = tonumber(CS.System.Convert.ToInt32(
          CS.Lens.Gameplay.Modules.Azur.GameTime.GetServerPeriod())) or 0,
        position = {x = tonumber(p.x), y = tonumber(p.y), z = tonumber(p.z)},
      }
      send(ids.CSProtoCatchPet, "提交星结捕获", payload, function(rsp2, code2)
        local c2 = tonumber(code2) or 0
        if cap.stage ~= "pet" then return end
        if c2 ~= 0 then cap.stage = "failed"; cap.error = "提交星结被拒绝（" .. c2 .. "）"; return end
        local success = type(rsp2) == "table" and rsp2.success == true
        cap.success = success
        cap.guid = rsp2 and tostring(rsp2.guid or 0) or "0"
        cap.stage = "over"
        cap.deadline = now() + bounded(waitSeconds, 12, 1, 30)
        send(ids.CSProtoCatchPetPlayOver, "确认星结结算",
          {tar_id = uuid, day_weather = tonumber(CS.System.Convert.ToInt32(
            CS.Lens.Gameplay.Modules.Azur.GameTime.GetServerPeriod())) or 0},
          function(_, code3)
            local c3 = tonumber(code3) or 0
            if c3 ~= 0 then
              cap.stage = "done"
              cap.error = "结算确认被拒绝（" .. c3 .. "），捕获结果以伺服器为准"
              return
            end
            cap.stage = "done"
            if not success then
              S.history = S.history or {}
              table.insert(S.history, 1, {
                t = os and os.date and os.date("%H:%M:%S") or "--:--:--",
                name = tostring(row and row.name or cap.uuid),
                before = cap.dex_before or 0,
                after = cap.dex_before or 0,
                ok = false,
                ball = cap.ball or 0,
                ballName = cap.ball_name or "",
                special = (cap.row and cap.row.special) or nil,
              })
              while #S.history > 50 do table.remove(S.history) end
            end
            if success then
              local caughtName = tostring(row and row.name or cap.uuid)
              S.dexCache = {}
              local before = tonumber(cap.dex_before) or 0
              local after = before + 1
              local petId = cap.row and tonumber(cap.row.pet_id) or 0
              if petId and petId > 0 then
                local counted = dexCount(petId, nil)
                -- 伺服器的图鉴同步可能晚于结算包，读数还是旧值时至少按 +1 记，
                -- 避免历史里出现“3→3”。
                if counted then after = math.max(counted, before + 1) end
              end
              S.history = S.history or {}
              local record = {
                t = os and os.date and os.date("%H:%M:%S") or "--:--:--",
                name = caughtName,
                before = before,
                after = after,
                ok = true,
                ball = cap.ball or 0,
                ballName = cap.ball_name or "",
                special = (cap.row and cap.row.special) or nil,
              }
              table.insert(S.history, 1, record)
              while #S.history > 50 do table.remove(S.history) end
              -- 捕捉后立即强制重读图鉴（必要时 1 秒后重试，最多 5 次）
              if petId and petId > 0 then
                S.dexReflow = {petId = petId, row = record, before = before, tries = 0, at = now() + 1}
              end
              note("星结成功：" .. caughtName)
            else
              cap.error = "伺服器返回星结未成功：" .. tostring(row.name or row.uuid)
            end
          end)
      end)
    end)
  if not ok then
    cap.stage = "idle"
    return false, tostring(err)
  end
  return true, nil
end

local function advanceCapture()
  local cap = captureState()
  if cap.stage == "idle" or cap.stage == "done" or cap.stage == "failed" then return nil end
  if now() > (cap.deadline or 0) then
    local stage = cap.stage
    cap.stage = "failed"
    cap.error = "星结协议等待回包超时（" .. tostring(stage) .. "），未重复提交"
    return cap.error
  end
  return nil
end
advanceCapture = profWrap("advanceCapture", advanceCapture)

-- 主状态机 ---------------------------------------------------------------
-- 运行时隐藏伤害数字（游戏自带的屏蔽开关 DamageTextManager.gmBlockDamageText），停止时还原原值
local function applyDamageText()
  local want = S.hideDamage == true and S.enabled ~= false
  if want and not S.damageBlocked then
    pcall(function()
      local M = CS.Lens.Gameplay.Modules.BigWorld.DamageTextManager
      S.damageOrig = M.gmBlockDamageText == true
      M.gmBlockDamageText = true
      S.damageBlocked = true
    end)
  elseif not want and S.damageBlocked then
    pcall(function() CS.Lens.Gameplay.Modules.BigWorld.DamageTextManager.gmBlockDamageText = S.damageOrig == true end)
    S.damageBlocked = false
  end
end

local function phaseReset()
  S.phase = "idle"
  S.target = nil
  S.weakenHits = 0
  S.nextWeaken = 0
end

local function targetKey(row)
  if not row then return "" end
  if row.uuid then return "u:" .. tostring(row.uuid) end
  if row.object_id then return "p:" .. tostring(row.object_id) end
  return ""
end

-- 返回 row, err, detail。detail 说明“为什么一个都没选出来”，便于介面直接显示。
-- 特殊个体优先：在大范围（预设 150m）内找闪光/异色/星彩，跳过已访问与 BOSS
local function pickSpecial(radius)
  local limit = math.max(radius, 150)
  local rows = scanNear(limit)
  local best, bestDistance
  for _, row in ipairs(rows) do
    local key = row.uuid and ("e" .. tostring(row.uuid)) or nil
    if row.special and not row.beast and not (key and S.visited[key]) and not (row.boss and S.skipBoss) then
      if not bestDistance or (row.distance or 0) < bestDistance then best, bestDistance = row, row.distance or 0 end
    end
  end
  return best
end

-- 只挑图鉴未满的（用于“指定全图也抓未满”这条路径：它必须真正看图鉴，
-- 不能被指定全图模式的 ignoreDex 关掉过滤）
local function pickUnfilled(radius, dexLimit, allowUnknown)
  local rows = scanNear(radius)
  if S.scanJob then return nil end   -- 没扫完的一遍还没有图鉴次数，不能拿来判断“未满”
  local best, bestDistance
  for _, row in ipairs(rows) do
    local key = row.uuid and ("e" .. tostring(row.uuid)) or nil
    if not entityBlocked(row) and not row.beast and not (row.boss and S.skipBoss) and not killListed(row.name, row.pet_id) then
      local open
      if row.dex ~= nil then open = row.dex < dexLimit
      else open = allowUnknown and true or false end
      if open and (not bestDistance or (row.distance or 0) < bestDistance) then
        best, bestDistance = row, row.distance or 0
      end
    end
  end
  return best
end

-- 点位自带 petId：只有图鉴还没满 5 只的物种才值得传过去。返回 nil 表示这批点位
-- 没有 petId（旧资料），呼叫方退回原来的“盲传任意点位”。
local function unfilledPointNames(dexLimit)
  local names, known, seen = {}, false, {}
  for _, row in ipairs(S.points or {}) do
    local pet = tonumber(row.pet) or 0
    -- A habitat marker names the species that live around it but holds no creature on arrival.
    local habitat = tostring(row.kind or "") == "KiboArea"
    if pet > 0 and not habitat then
      known = true
      local count = dexCount(pet)
      if (count == nil or count < dexLimit) and row.name and #row.name > 0 and not seen[row.name] then
        seen[row.name] = true
        names[#names + 1] = row.name
      end
    end
  end
  if not known then return nil end
  return names
end

local function pickNear(radius, dexLimit, allowUnknown, weakenBoss)
  local rows, err = scanNear(radius)
  if err then return nil, err end
  -- 没扫完的一遍：图鉴次数还没查，未知会被当成“未满”，宁可这次不抓
  if S.scanJob then return nil, nil, nil end
  -- 附近模式只抓捕捉名单里的（名单为空就只抓闪光/特殊个体）；补充图鉴模式抓图鉴未满的。
  -- 两种模式都不抓杀戮名单里的
  local function listOk(row)
    if killListed(row.name, row.pet_id) then return false end
    if S.mode == "near" then return captureListed(row.name, row.pet_id) end
    return true
  end
  local origin = playerPosition()
  local t = now()
  local cooled, full, blocked, airborne, unlisted = 0, 0, 0, 0, 0
  local specialBest, specialDistance
  local originY = origin and origin.y or 0
  for _, row in ipairs(rows) do
    local entityKey = row.uuid and ("e" .. tostring(row.uuid)) or nil
    local untilTime = S.cooldown[row.uuid]
    if entityBlocked(row) or row.beast then
      blocked = blocked + 1
    elseif row.boss and S.skipBoss then
      blocked = blocked + 1
    elseif row.special then
      -- 特殊个体无检视鉴上限，且优先顺序最高
      if not specialDistance or (row.distance or 0) < specialDistance then
        specialBest, specialDistance = row, row.distance or 0
      end
    elseif S.skipAir and math.abs((row.y or originY) - originY) > 12 then
      airborne = airborne + 1
    elseif untilTime and t < untilTime then
      cooled = cooled + 1
    elseif not listOk(row) then
      unlisted = unlisted + 1
    elseif (not row.catchable) and row.boss then
      -- 只有 BOSS 必须先打残；普通奇波即使介面返回不可捕捉也照常尝试（结果由伺服器裁决）。
      blocked = blocked + 1
    else
      local dex = row.dex
      local done = false
      if dex ~= nil and not S.ignoreDex then done = dex >= dexLimit end
      if dex == nil and not allowUnknown then done = true end
      if done then full = full + 1 else return row, nil, nil end
    end
  end
  if specialBest then return specialBest end
  -- 先挑“站在这里就能抓”的（≤ ARRIVE_RADIUS），避免刚落地就飞走
  local closeBest, closeDistance
  for _, row in ipairs(rows) do
    local key = row.uuid and ("e" .. tostring(row.uuid)) or nil
    if (row.distance or 0) <= ARRIVE_RADIUS and not entityBlocked(row)
       and not (row.boss and S.skipBoss) and not row.special and not row.beast and listOk(row) then
      local full = (not S.ignoreDex) and row.dex ~= nil and row.dex >= dexLimit
      if row.dex == nil and not allowUnknown then full = true end
      local untilTime = S.cooldown[row.uuid]
      if untilTime and t < untilTime then full = true end
      if not full and (not closeDistance or (row.distance or 0) < closeDistance) then
        closeBest, closeDistance = row, row.distance or 0
      end
    end
  end
  if closeBest then return closeBest end
  if #rows == 0 then return nil, nil, "半径内没有奇波" end
  return nil, nil, string.format("附近 %d 只：冷却 %d · 图鉴已满 %d · 不在名单 %d · 不可捕捉 %d · 空中 %d",
    #rows, cooled, full, unlisted, blocked, airborne)
end

local function pickSpawn(targets, origin)
  local rows, err = scanSpawnPoints(targets, origin)
  if err then return nil, err, rows end
  for _, row in ipairs(rows) do
    if not S.visited[targetKey(row)] then return row, nil, rows end
  end
  -- 刷新点名称与奇波名对不上时（不同客户端的表结构差异），退化为按刷新点顺序巡点：
  -- 到达后仍会按名称实体匹配，命中才捕捉，未命中的点会被标记为已访问。
  if #rows == 0 then
    local candidates = S.spawnAll or {}
    for _, row in ipairs(candidates) do
      if not S.visited[targetKey(row)] then return row, nil, rows end
    end
  end
  return nil, nil, rows
end


-- ===== 记录点模式：到点等载入 + 错峰批次投掷 =====
local function spotKey(p)
  return string.format("%.0f,%.0f,%.0f", p.x or 0, p.y or 0, p.z or 0)
end

local function spotStops(points)
  -- 扫描半径已经覆盖的点合并成一站（不只是相邻的点），保留第一次出现的顺序
  local merge = math.max(6, math.min(15, (S.spotRadius or 30) * 0.5))
  local stops = {}
  for _, p in ipairs(points or {}) do
    local covered = false
    for _, s in ipairs(stops) do
      if distance(s, p) <= merge then covered = true; break end
    end
    if not covered then stops[#stops + 1] = {x = p.x, y = p.y, z = p.z} end
  end
  return stops
end

-- 传送前检查：站点在实体载入范围内时，附近没有活着的目标就不用过去
local PRECHECK_STREAM = 45

local function spotSubmitJob(job)
  local ids, idError = protoIds()
  if not ids then job.stage = "failed"; job.error = idError or "协议表不可用"; return end
  if ids.CSProtoCatchPetCard ~= 11223 or ids.CSProtoCatchPet ~= 10714 or ids.CSProtoCatchPetPlayOver ~= 11224 then
    job.stage = "failed"; job.error = "星结协议版本不匹配"; return
  end
  local ball = pickBall()
  if not ball or ball <= 0 then job.stage = "failed"; job.error = "没有可用的星结卡"; return end
  local bag = world() and world().BagMgr
  if bag then
    local have = 0
    pcall(function() have = tonumber(bag:getItemNumByItemId(ball)) or 0 end)
    if have <= 0 then job.stage = "failed"; job.error = "当前星结道具数量不足"; return end
  end
  local uuid = tonumber(job.uuid)
  if not uuid or math.type(uuid) ~= "integer" or tostring(uuid) ~= job.uuid then
    job.stage = "failed"; job.error = "目标 UUID 无法转换"; return
  end
  local waitSeconds = bounded(S.waitSeconds or 12, 12, 1, 30)
  job.ball = ball
  job.ball_name = itemName(ball)
  do
    local store = GG("L_PetStore")
    if store then
      local okCheck, canAdd = pcall(function() return store:checkPetBoxCanAdd() end)
      if okCheck and canAdd == false then note("奇波仓库可能已满，仍尝试提交") end
    end
  end
  job.stage = "card"
  job.deadline = now() + waitSeconds
  S.stats = S.stats or {attempt = 0, ok = 0, fail = 0, last = ""}
  S.stats.attempt = (S.stats.attempt or 0) + 1
  send(ids.CSProtoCatchPetCard, "申请星结卡", {client_param = uuid, item_id = ball, is_create = true},
    function(rsp, code)
      if job.stage ~= "card" then return end
      local c = tonumber(code) or 0
      if c ~= 0 then job.stage = "failed"; job.error = "申请星结卡被拒绝（" .. c .. "）"; return end
      if type(rsp) ~= "table" then job.stage = "failed"; job.error = "申请星结卡回包为空"; return end
      local key = tonumber(rsp.catch_key)
      if not key or key <= 0 then job.stage = "failed"; job.error = "伺服器未返回星结卡凭据"; return end
      job.key = key
      job.stage = "pet"
      job.deadline = now() + waitSeconds
      local em = entityManager()
      local h = em.GetEntity(job.entity_id)
      local _, d = entityOf(h)
      if not d or tostring(d.UUID) ~= job.uuid then
        job.stage = "failed"; job.error = "目标已离开"; return
      end
      local p = d:GetPosition()
      send(ids.CSProtoCatchPet, "提交星结捕获", {
        tar_id = uuid, item_id = ball, catch_key = key,
        day_weather = tonumber(CS.System.Convert.ToInt32(
          CS.Lens.Gameplay.Modules.Azur.GameTime.GetServerPeriod())) or 0,
        position = {x = tonumber(p.x), y = tonumber(p.y), z = tonumber(p.z)},
      }, function(rsp2, code2)
        if job.stage ~= "pet" then return end
        local c2 = tonumber(code2) or 0
        if c2 ~= 0 then job.stage = "failed"; job.error = "提交星结被拒绝（" .. c2 .. "）"; return end
        job.server_success = type(rsp2) == "table" and rsp2.success == true
        job.stage = "over"
        job.deadline = now() + waitSeconds
        send(ids.CSProtoCatchPetPlayOver, "确认星结结算", {
          tar_id = uuid, day_weather = tonumber(CS.System.Convert.ToInt32(
            CS.Lens.Gameplay.Modules.Azur.GameTime.GetServerPeriod())) or 0,
        }, function(_, code3)
          local c3 = tonumber(code3) or 0
          job.stage = "done"
          job.ok = (c3 == 0) and job.server_success
          if not job.ok then job.error = c3 ~= 0 and ("结算确认被拒绝（" .. c3 .. "）") or "星结未成功" end
        end)
      end)
    end)
end

local function spotJobVerify(job)
  local handle
  pcall(function() handle = entityManager().GetEntity(job.entity_id) end)
  local _, d = entityOf(handle)
  local stillThere = d ~= nil and tostring(d.UUID) == job.uuid
  local hp = 0
  if d then pcall(function() hp = tonumber(d.aliveProperty.hp) or 0 end) end
  if (not stillThere) or hp <= 0 then return true end
  local before = tonumber(job.dex_before) or 0
  if job.pet_id and tonumber(job.pet_id) and tonumber(job.pet_id) > 0 and before > 0 then
    S.dexCache = S.dexCache or {}
    S.dexCache["p" .. tostring(job.pet_id)] = nil
    local counted = dexCount(tonumber(job.pet_id), handle)
    if counted and counted > before then return true end
  end
  return false
end

local function spotResolveJob(R, job)
  local key = job.uuid
  S.stats = S.stats or {attempt = 0, ok = 0, fail = 0, last = ""}
  do
    local before = tonumber(job.dex_before) or 0
    local caught = job.stage == "caught"
    S.history = S.history or {}
    table.insert(S.history, 1, {
      t = os and os.date and os.date("%H:%M:%S") or "--:--:--",
      name = tostring(job.name or ""),
      before = before,
      after = caught and (before + 1) or before,
      ok = caught,
      ball = job.ball or 0,
      ballName = job.ball_name or "",
      special = job.special,
    })
    while #S.history > 50 do table.remove(S.history) end
  end
  if job.stage == "caught" then
    R.caught[key] = true
    R.attempts[key] = nil
    S.stats.ok = (S.stats.ok or 0) + 1
    S.dexCache = {}
    note(string.format("抓到 %s（第 %d 个点）", tostring(job.name or ""), R.index or 0))
  else
    local attempts = (R.attempts[key] or 0) + 1
    R.attempts[key] = attempts
    S.stats.fail = (S.stats.fail or 0) + 1
    S.stats.last = tostring(job.error or "星结失败")
    if job.special then
      note(string.format("%s 是闪光奇波，第 %d 次失败（%s），继续抓", tostring(job.name or ""), attempts, tostring(job.error or "")))
    elseif attempts >= (S.spotAttempts or 10) then
      R.givenUp[key] = true
      if job.entity_id and not S.captureOnly then
        S.killing = {entity_id = job.entity_id, name = job.name, tries = 0, hp0 = 0}
        note(string.format("%s 连续 %d 次没抓到，改为击杀", tostring(job.name or ""), attempts))
      else
        note(string.format("%s 连续 %d 次没抓到，本轮放弃", tostring(job.name or ""), attempts))
      end
    else
      note(string.format("%s 第 %d 次失败（%s），继续补投", tostring(job.name or ""), attempts, tostring(job.error or "")))
    end
  end
end

local function spotJobsTick(R)
  local jobs = R.jobs
  if not jobs or #jobs == 0 then return end
  local t = now()
  for i = #jobs, 1, -1 do
    local job = jobs[i]
    if job.stage == "card" or job.stage == "pet" or job.stage == "over" then
      if t >= (job.deadline or 0) then job.stage = "failed"; job.error = "星结协议等待超时" end
    elseif job.stage == "done" then
      if job.ok then
        if S.verifyCapture then
          job.stage = "verify"; job.verify_until = t + 8
        else
          job.stage = "caught"
        end
      else
        job.stage = "failed"; job.error = job.error or "星结未成功"
      end
    elseif job.stage == "verify" then
      if spotJobVerify(job) then
        job.stage = "caught"
      elseif t >= (job.verify_until or 0) then
        job.stage = "failed"; job.error = "未确认抓到（图鉴没加、实体还在）"
      end
    end
    if job.stage == "caught" or job.stage == "failed" then
      table.remove(jobs, i)
      spotResolveJob(R, job)
    end
  end
end

local function spotEnqueue(R, row)
  local key = tostring(row.uuid)
  if not key or R.caught[key] or R.givenUp[key] then return end
  for _, job in ipairs(R.jobs or {}) do if job.uuid == key then return end end
  local job = { uuid = key, entity_id = row.entity_id, name = row.name or "", stage = "queued",
                pet_id = row.pet_id, special = row.special, dex_before = tonumber(row.dex) or 0 }
  pcall(function()
    local counted = dexCount(tonumber(row.pet_id) or 0, handleOf(row))
    if counted then job.dex_before = counted end
  end)
  R.jobs[#R.jobs + 1] = job
end

local function petBoxCount()
  local store = GG("L_PetStore")
  if not store then return 0 end
  local ok, list = pcall(function() return store:getPetList() end)
  if not ok or type(list) ~= "table" then return 0 end
  local count = 0
  for _ in pairs(list) do count = count + 1 end
  return count
end

local function catchCardCount()
  local ball = pickBall()
  local w = world()
  if not ball or ball <= 0 or not w or not w.BagMgr then return 0 end
  local ok, value = pcall(function() return w.BagMgr:getItemNumByItemId(ball) end)
  if not ok then return 0 end
  return tonumber(value) or 0
end

local function spotNextStop(R)
  R.index = R.index + 1
  R.jobs = {}
  R.phase = "travel"
  R.retried = false
  S.scanCache = {}
  if R.index > #R.stops then
    if not S.cycleInit then
      S.cycleInit = true
      S.cycleDelayUntil = now() + 2.0
    end
    if now() < (S.cycleDelayUntil or 0) then
      return string.format("busy|等待 %.1fs 后处理放生/制作", (S.cycleDelayUntil or now()) - now())
    end
    local threshold = S.releaseThreshold or 550
    local card_threshold = S.craftThreshold or 200
    if S.killMode then
      if S.autoCraft and not S.cycleCraftDone then
        S.cycleCraftDone = true
        local cards = catchCardCount()
        if cards < card_threshold then
          note(string.format("杀怪模式：星结卡 %d 张，低于 %d，先制作", cards, card_threshold))
          return string.format("craft|星结卡 %d 张，低于 %d，开始制作", cards, card_threshold)
        end
      end
    elseif S.killOnFull then
      local count = petBoxCount()
      if count >= threshold then
        if S.autoCraft and not S.cycleCraftDone then
          S.cycleCraftDone = true
          local cards = catchCardCount()
          if cards < card_threshold then
            note(string.format("星结卡 %d 张，低于 %d，先制作", cards, card_threshold))
            return string.format("craft|星结卡 %d 张，低于 %d，开始制作", cards, card_threshold)
          end
        end
        S.cycleReleaseDone = nil
        S.cycleCraftDone = nil
        local seconds = math.floor(((R.t0 and R.t0 > 0) and R.t0 or now()) + (S.respawnSeconds or 600) - now())
        S.spotRound = nil
        return string.format("killmode|%d|奇波数量 %d 只，达到 %d，本轮结束后转杀怪模式",
          math.max(0, seconds), count, threshold)
      end
      if S.autoCraft and not S.cycleCraftDone then
        S.cycleCraftDone = true
        local cards = catchCardCount()
        if cards < card_threshold then
          note(string.format("星结卡 %d 张，低于 %d，先制作", cards, card_threshold))
          return string.format("craft|星结卡 %d 张，低于 %d，开始制作", cards, card_threshold)
        end
      end
    else
      if not S.cycleReleaseDone then
        S.cycleReleaseDone = true
        local count = petBoxCount()
        if count > threshold then
          note(string.format("奇波小屋 %d 只，超过 %d，先放生", count, threshold))
          return string.format("release|奇波小屋 %d 只，超过 %d，开始放生", count, threshold)
        end
      end
      if S.autoCraft and not S.cycleCraftDone then
        S.cycleCraftDone = true
        local cards = catchCardCount()
        if cards < card_threshold then
          note(string.format("星结卡 %d 张，低于 %d，先制作", cards, card_threshold))
          return string.format("craft|星结卡 %d 张，低于 %d，开始制作", cards, card_threshold)
        end
      end
    end
    S.cycleReleaseDone = nil
    S.cycleCraftDone = nil
    S.cycleInit = nil
    -- A round where no stop was reached (all skipped) has t0 = 0: count the wait from now.
    local t0 = (R.t0 and R.t0 > 0) and R.t0 or now()
    local seconds = math.floor(t0 + (S.respawnSeconds or 600) - now())
    S.spotRound = nil
    if seconds > 0 then
      note(string.format("本轮 %d 个点完成，用时 %d 秒；刷新间隔 %d 秒从本轮开始时计时，再等 %d 秒开始下一轮",
        #R.stops, math.floor(now() - t0), math.floor(tonumber(S.respawnSeconds) or 600), seconds))
      return string.format("wait|%d|记录点：本轮 %d 个点完成，原地待机等待刷新", seconds, #R.stops)
    end
    return "rescan|记录点：本轮完成，立即开始下一轮"
  end
  return string.format("busy|前往第 %d 个点", R.index)
end

function S.recordSpecialCreature(candidate)
  S.specialRecords = S.specialRecords or {}
  local key = tostring(candidate.uuid)
  for _, row in ipairs(S.specialRecords) do
    if row.key == key then return end
  end
  S.specialRecords[#S.specialRecords + 1] = {
    key = key,
    name = tostring(candidate.name or ""),
    kind = tostring(candidate.special or ""),
    x = candidate.x, y = candidate.y, z = candidate.z,
    at = now(),
  }
  note(string.format("记录特殊个体：%s（%s）", tostring(candidate.name or ""), tostring(candidate.special or "")))
end

function S.exportSpecialRecords()
  local lines = {}
  for _, row in ipairs(S.specialRecords or {}) do
    lines[#lines + 1] = string.format("%s|%s|%.1f|%.1f|%.1f", row.name, row.kind, row.x or 0, row.y or 0, row.z or 0)
  end
  return table.concat(lines, "\n")
end

function S.clearSpecialRecords()
  S.specialRecords = {}
  return "ok"
end

local function spotTick(origin, nameList)
  local points = S.spotPoints or {}
  if #points == 0 then return "idle|记录点模式：还没有记录点，走到刷新点后在「记录点」页点“记录当前位置”" end
  if #nameList == 0 and #(S.killWanted or {}) == 0 and not S.killMode then
    return "idle|记录点模式：请先在「目标」页新增要捕捉或击杀的奇波"
  end
  local t = now()
  if S.killing then
    local state = nil
    state = killStep()   -- 每次调用内部已按 S.killHits 连打多段
    if state == "hitting" then
      return string.format("busy|击杀 %s（已打 %d 段）", S.killing.name or "", S.killing.tries)
    end
    local finished = S.killing and S.killing.name or ""
    S.killing = nil
    if state == "dead" then
      S.killCount = (S.killCount or 0) + 1
      if finished ~= "" then note("已击杀：" .. finished .. "（累计 " .. tostring(S.killCount) .. "）") end
    elseif state == "gone" then
      S.killGone = (S.killGone or 0) + 1
      if finished ~= "" then note("目标消失：" .. finished .. "（消失 " .. tostring(S.killGone) .. "）") end
    elseif state == "giveup" then
      S.killGiveUp = (S.killGiveUp or 0) + 1
      if finished ~= "" then note("放弃击杀：" .. finished .. "（放弃 " .. tostring(S.killGiveUp) .. "）") end
    end
    if not S.killing and S.killQueue and #S.killQueue > 0 then
      S.killing = table.remove(S.killQueue, 1)
      return string.format("busy|击杀 %s", tostring(S.killing.name or ""))
    end
  end
  local R = S.spotRound
  -- 站点变了（重新规划或增删记录点）：正在进行的一轮作废，按新站点从头开始，
  -- 否则「停止后保留本轮计时」会让旧路线的整轮站点继续跑下去
  if R and R.pointsText ~= S.spotPointsText then
    note(string.format("路线站点已改变（%d → %d 个点），按新路线重新开始一轮", #(R.stops or {}), #points))
    S.spotRound, S.killQueue, S.killing = nil, nil, nil
    R = nil
  end
  if not R then
    R = { stops = spotStops(points), index = 0, phase = "travel", t0 = 0, pointsText = S.spotPointsText,
          caught = {}, givenUp = {}, attempts = {}, jobs = {}, retried = false, killed = {} }
    S.spotRound = R
    -- 连续几轮都空的站点视为错误点位；站点列表变了（重新规划）就重新统计
    local sig = {}
    for _, stop in ipairs(R.stops) do sig[#sig + 1] = spotKey(stop) end
    sig = table.concat(sig, ";")
    if S.spotEmptySig ~= sig then S.spotEmptySig, S.spotEmpty = sig, {} end
  end
  S.spotEmpty = S.spotEmpty or {}
  spotJobsTick(R)
  if R.phase == "travel" then
    if R.index == 0 then R.index = 1 end
    local stop = R.stops[R.index]
    if not stop then return spotNextStop(R) end
    local arrived = distance(origin, stop) <= ARRIVE_RADIUS
    if not arrived and not R.retried then
      local key = spotKey(stop)
      if (S.spotEmpty[key] or 0) >= 3 and not S.killMode then
        if (S.spotEmpty[key] or 0) == 3 then
          S.spotEmpty[key] = 4
          note(string.format("第 %d 个点（%s）连续 3 轮没有目标，视为错误点位，之后跳过", R.index, key))
        end
        return spotNextStop(R)
      end
      local r = math.min(S.spotRadius or 30, 25)
      local d = distance(origin, stop)
      if d + r <= PRECHECK_STREAM and R.prechecked ~= R.index then
        local rows = spotScanStep(d + r)
        if not rows then return string.format("busy|检查第 %d 个点", R.index) end
        R.prechecked = R.index
        local found = false
        for _, row in ipairs(rows) do
          if distance(row, stop) <= r and rowAlive(row) and rowIsTarget(row) then found = true; break end
        end
        if not found then
          note(string.format("第 %d 个点（%s）附近没有活着的目标，不传送", R.index, key))
          return spotNextStop(R)
        end
      end
    end
    if arrived then
      if (R.t0 or 0) <= 0 then R.t0 = t end
      R.phase = "settle"
      R.settleUntil = t + (S.spotSettleSeconds or 10)
      R.retried = false
      R.arrivedAt = t
      R.worked = false
      S.spotScanJob = nil
      S.spotScanNext = nil
      note(string.format("到达第 %d/%d 个点，等待奇波载入", R.index, #R.stops))
      return string.format("busy|到达第 %d 个点，等待奇波载入", R.index)
    end
    if R.retried then
      note(string.format("第 %d 个点两次传送都没到位，跳过", R.index))
      return spotNextStop(R)
    end
    R.retried = true
    note(string.format("传送到第 %d/%d 个点（%s）", R.index, #R.stops, spotKey(stop)))
    return string.format("goto|%.2f|%.2f|%.2f", stop.x, stop.y, stop.z)
  end
  if R.phase == "settle" then
    if S.killMode then
      R.killed = R.killed or {}
      local radius = S.killRadius or S.spotRadius or 30
      local fresh, victims = 0, {}
      local scanned, passStart = spotScanStep(radius)
      if not scanned then
        return string.format("busy|第 %d 个点扫描中（%.0fs）", R.index, math.max(0, (R.settleUntil or t) - t))
      end
      -- 先等落地时间（S.spotLandSeconds，可调）过去、怪物载入完再开杀；闪光照常立即捕捉
      local landed = (R.arrivedAt or t) + math.max(0, tonumber(S.spotLandSeconds) or 2)
      local afterLanding = (passStart or 0) >= landed
      for _, candidate in ipairs(scanned) do
        if (candidate.special or candidate.name_known) and (candidate.distance or 0) <= radius then
          local key = tostring(candidate.uuid)
          if not R.caught[key] and not R.givenUp[key] and not R.killed[key] then
            if candidate.special and not candidate.boss then
              if S.recordSpecialOnly then
                S.recordSpecialCreature(candidate)
              else
                spotEnqueue(R, candidate)
                fresh = fresh + 1
              end
            elseif afterLanding and candidate.name_known and nameAllowed(candidate.name, candidate.pet_id)
                   and #victims < 8 and rowStillAlive(candidate) then
              victims[#victims + 1] = candidate
            end
          end
        end
      end
      if #victims > 0 and S.groupKill then
        S.killQueue = S.killQueue or {}
        for _, target in ipairs(victims) do
          local key = tostring(target.uuid)
          if not R.killed[key] then
            R.killed[key] = true
            S.killQueue[#S.killQueue + 1] = {entity_id = target.entity_id, name = target.name, hp0 = target.hp}
          end
        end
        if not S.killing and #S.killQueue > 0 then
          S.killing = table.remove(S.killQueue, 1)
          return string.format("busy|击杀 %s", tostring(S.killing.name or ""))
        end
      elseif #victims > 0 then
        local target = victims[1]
        R.killed[tostring(target.uuid)] = true
        S.killing = {entity_id = target.entity_id, name = target.name, tries = 0, hp0 = target.hp}
        return string.format("busy|击杀 %s", tostring(target.name or ""))
      end
      if fresh > 0 then
        R.phase = "capture"
        R.nextSubmit = 0
        return string.format("busy|第 %d 个点发现 %d 只闪光奇波，开始捕捉", R.index, fresh)
      end
      if t >= (R.settleUntil or 0) and afterLanding then
        note(string.format("第 %d 个点选杀完成，跳转", R.index))
        return spotNextStop(R)
      end
      return string.format("busy|第 %d 个点继续扫描（%.0fs）", R.index, (R.settleUntil or t) - t)
    end
    -- 杀戮名单：先把本站的杀戮目标排进击杀队列（闪光和特殊个体永远捕捉，不杀）。
    -- 击杀只从落地时间（S.spotLandSeconds）之后开始的扫描算起：先等载入再开杀，
    -- 否则落地前就把先载入的几只打掉，后载入的又要再等一轮
    local nearby, passStart = spotScanStep(S.spotRadius or 30)
    if not nearby then
      return string.format("busy|第 %d 个点等待载入（%.0fs）", R.index, math.max(0, (R.settleUntil or t) - t))
    end
    local landed = (R.arrivedAt or t) + math.max(0, tonumber(S.spotLandSeconds) or 2)
    local afterLanding = (passStart or 0) >= landed
    R.killed = R.killed or {}
    local victims = {}
    if afterLanding then
      for _, candidate in ipairs(nearby) do
        local key = tostring(candidate.uuid)
        if candidate.name_known and not candidate.special and killListed(candidate.name, candidate.pet_id)
           and (candidate.distance or 0) <= (S.spotRadius or 30) and not R.killed[key] and #victims < 8
           and rowStillAlive(candidate) then
          victims[#victims + 1] = candidate
        end
      end
    end
    if #victims > 0 then
      S.killQueue = S.killQueue or {}
      for _, target in ipairs(victims) do
        R.killed[tostring(target.uuid)] = true
        S.killQueue[#S.killQueue + 1] = {entity_id = target.entity_id, name = target.name, tries = 0, hp0 = target.hp}
      end
      if not S.killing then S.killing = table.remove(S.killQueue, 1) end
      R.worked = true
      return string.format("busy|第 %d 个点击杀 %d 只杀戮名单奇波", R.index, #victims)
    end
    local fresh = 0
    for _, candidate in ipairs(nearby) do
      if (candidate.special or (candidate.name_known and captureListed(candidate.name, candidate.pet_id)))
         and (candidate.distance or 0) <= (S.spotRadius or 30) then
        local key = tostring(candidate.uuid)
        if candidate.special and S.recordSpecialOnly then
          S.recordSpecialCreature(candidate)
        elseif not R.caught[key] and not R.givenUp[key] then
          spotEnqueue(R, candidate); fresh = fresh + 1
        end
      end
    end
    local stop = R.stops[R.index]
    local key = stop and spotKey(stop) or ""
    if fresh > 0 then
      S.spotEmpty[key] = 0
      R.worked = true
      R.phase = "capture"
      R.nextSubmit = 0
      return string.format("busy|第 %d 个点发现 %d 只名单奇波，开始投掷", R.index, fresh)
    end
    -- 落地后，附近的怪物已经载入却没有名单目标：不用等满，直接下一站
    -- 只认落地时间（S.spotLandSeconds，可调，设备慢时怪物载入得晚）之后才开始的一遍扫描，
    -- 避免怪物还没载入就下"没有目标"的结论；落地时间内扫到的捕捉目标照常捕捉
    local settle = S.spotSettleSeconds or 10
    local early, found = false, false
    if afterLanding then
      local loaded = false
      for _, row in ipairs(nearby) do
        if rowAlive(row) then
          loaded = true
          if rowIsTarget(row) then found = true; break end
        end
      end
      early = loaded and not found
    end
    -- 本站已经杀过/抓过：目标清完就走，不算空点（否则连续 3 轮后会被当成错误点位跳过）
    if R.worked and afterLanding and not found and not S.killing and #(S.killQueue or {}) == 0 then
      S.spotEmpty[key] = 0
      note(string.format("第 %d 个点的目标已处理完，前往下一站", R.index))
      return spotNextStop(R)
    end
    if early or (t >= (R.settleUntil or 0) and afterLanding) then
      S.spotEmpty[key] = (S.spotEmpty[key] or 0) + 1
      if early then
        note(string.format("第 %d 个点附近只有非名单怪物（%s），前往下一站", R.index, rowNames(nearby)))
      else
        note(string.format("第 %d 个点（%s）等了 %d 秒没刷出名单奇波（附近：%s），跳过",
          R.index, key, settle, rowNames(nearby)))
      end
      return spotNextStop(R)
    end
    return string.format("busy|第 %d 个点等待载入（%.0fs）", R.index, (R.settleUntil or t) - t)
  end
  if R.phase == "capture" then
    local queued, inflight = 0, 0
    for _, job in ipairs(R.jobs) do
      if job.stage == "queued" then queued = queued + 1 else inflight = inflight + 1 end
    end
    if queued > 0 then
      local canSubmit = (S.spotBatch ~= false) or inflight == 0
      if canSubmit and t >= (R.nextSubmit or 0) then
        local job
        for _, j in ipairs(R.jobs) do if j.stage == "queued" then job = j; break end end
        if job then spotSubmitJob(job); R.nextSubmit = t + (S.spotStagger or 0.5) end
      end
      return string.format("busy|第 %d 个点投掷中（排队 %d，进行中 %d）", R.index, queued, inflight)
    end
    if inflight > 0 then
      return string.format("busy|第 %d 个点等待 %d 个星结结果", R.index, inflight)
    end
    -- 本站投掷全部结束后，用一遍新的完整扫描复查剩下的名单奇波
    R.recheckFrom = R.recheckFrom or t
    local rows, passStart = spotScanStep(S.spotRadius or 30)
    if not rows or (passStart or 0) < R.recheckFrom then
      return string.format("busy|第 %d 个点复查剩余奇波", R.index)
    end
    R.recheckFrom = nil
    local remain = 0
    for _, candidate in ipairs(rows) do
      if candidate.name_known and captureListed(candidate.name, candidate.pet_id)
         and (candidate.distance or 0) <= (S.spotRadius or 30) then
        local key = tostring(candidate.uuid)
        if not R.caught[key] and not R.givenUp[key] and (R.attempts[key] or 0) < (S.spotAttempts or 10) then
          spotEnqueue(R, candidate); remain = remain + 1
        end
      end
    end
    if remain > 0 then
      R.nextSubmit = 0
      return string.format("busy|第 %d 个点补投 %d 只", R.index, remain)
    end
    return spotNextStop(R)
  end
  return "busy"
end
spotTick = profWrap("spotTick", spotTick)

local installToastFilter

-- ===== 自动放生 / 自动制卡 =====
-- 放生只针对“本次开始运行后新进仓库的奇波”：开始时记下仓库里已有的 guid，之后新出现的才算本次捕捉到的。
-- 放生条件：不是闪光/异色/星彩，六项资质（comprehension[].level 1~9 = F~SSS）没有一项达到 S（7）。
-- 已锁定、喂过果子、绑角色、在岗（家园/牧场/展示台/坐骑轮盘）、游戏标记不能放生的一律保留；
-- 资质还没读到的也保留。放生走游戏自己的 petMgr:ReqRemovePet，一组最多 10 只，一次只有一个请求在路上。
-- 制卡走快速生产 L_ProductStore:req_CSProtoSimpleProductStart，做好的卡直接进背包。
local RELEASE_GROUP = 10
local RELEASE_SETTLE = 2.0     -- 新奇波出现后等几秒再判断（等资质数据同步）
local RELEASE_TIMEOUT = 10
local RELEASE_TRIES = 3
local S_RANK = 7

local function petList()
  local store = GG("L_PetStore")
  if not store then return nil end
  local ok, list = pcall(function() return store:getPetList() end)
  if ok and type(list) == "table" then return list, store end
  return nil
end

local function petIsSpecial(store, p)
  if (tonumber(p.special) or 0) > 0 or (tonumber(p.color) or 0) > 0 then return true end
  for _, fn in ipairs({"getIsFlash", "getIsColor", "getIsSpecial"}) do
    local ok, v = pcall(function() return store[fn](store, p) end)
    if ok and v == true then return true end
  end
  return false
end

-- 返回保留原因；nil 表示可以放生
local function petKeepReason(store, p)
  if p.is_lock == true then return "已锁定" end
  if p.canNotRelease == true then return "游戏标记不能放生" end
  if petIsSpecial(store, p) then return "闪光/异色/星彩" end
  if petRare(p.petId or p.id) then return "稀有种" end
  if p.hero_id ~= nil and tostring(p.hero_id) ~= "0" then return "已绑角色" end
  if (tonumber(p.work_status) or 0) ~= 0 or (tonumber(p.work_build) or 0) ~= 0 or
     (tonumber(p.show_build_guid) or 0) ~= 0 or (tonumber(p.roulette_pos) or 0) ~= 0 then
    return "在岗"
  end
  local count, best = 0, 0
  for _, c in pairs(type(p.comprehension) == "table" and p.comprehension or {}) do
    if type(c) == "table" then
      count = count + 1
      if c.feed_fruit == true then return "已喂果子" end
      best = math.max(best, tonumber(c.level) or 0, tonumber(c.init_level) or 0)
    end
  end
  if count == 0 then return "资质未读到" end
  if best >= S_RANK then return "有 S 及以上资质" end
  return nil
end

local function petRunBase()
  local list = petList()
  local base = {}
  for _, p in pairs(list or {}) do
    if type(p) == "table" and p.guid ~= nil then base[tostring(p.guid)] = true end
  end
  return base
end

-- 放生回包后游戏会弹“返还素材”的奖励窗口：PetManager 回包 → WorldAdapter.showRewards →
-- L_AzurMediator.showRewards → L_RewardManager:showPage（飞字时 L_FlyMsgManager:showItemServerRewards）。
-- 后两个是运行时按全局名查的，放生请求在路上和回包后几秒内把它们拦掉；停止或卸载时由 S.restoreToasts 还原
local REWARD_HOOKS = {{"L_RewardManager", "showPage"}, {"L_FlyMsgManager", "showItemServerRewards"}}
local REWARD_MUTE_AFTER = 2.0

local function releaseMuting()
  local R = S.rel
  return S.enabled == true and R ~= nil and (R.inflight ~= nil or now() < (R.muteUntil or 0))
end

local function installRewardMute()
  S.rewardOriginals = S.rewardOriginals or {}
  for _, hook in ipairs(REWARD_HOOKS) do
    local key = hook[1] .. "." .. hook[2]
    local obj = GG(hook[1])
    if obj and not S.rewardOriginals[key] then
      local fn
      pcall(function() fn = obj[hook[2]] end)
      if type(fn) == "function" then
        local ok = pcall(function()
          obj[hook[2]] = function(...)
            if releaseMuting() then return end
            return fn(...)
          end
        end)
        if ok then S.rewardOriginals[key] = {obj = obj, method = hook[2], fn = fn} end
      end
    end
  end
end

local function releaseStep(t)
  local R = S.rel
  if R.inflight then
    if t - (R.sentAt or t) < RELEASE_TIMEOUT then return true end
    note("放生请求 10 秒没有回应，稍后重试")
    R.inflight = nil
  end
  local list, store = petList()
  if not list or not S.runPetBase then return false end
  local group, pending = {}, 0
  for _, p in pairs(list) do
    if type(p) == "table" and p.guid ~= nil then
      local key = tostring(p.guid)
      if not S.runPetBase[key] and not R.kept[key] and (R.tries[key] or 0) < RELEASE_TRIES then
        R.seen[key] = R.seen[key] or t
        if t - R.seen[key] >= RELEASE_SETTLE then
          local why = petKeepReason(store, p)
          if why == "资质未读到" and t - R.seen[key] < 30 then
            pending = pending + 1   -- 资质还没同步，下次再看
          elseif why then
            R.kept[key] = why
            note(string.format("保留 %s：%s", tostring(p.pet_name or key), why))
          elseif #group < (R.group or RELEASE_GROUP) then
            group[#group + 1] = p.guid
            R.names[key] = tostring(p.pet_name or key)
          else
            pending = pending + 1
          end
        else
          pending = pending + 1
        end
      end
    end
  end
  if #group == 0 then return pending > 0 end
  local okW, mgr = pcall(function() return CS.Lens.Gameplay.Modules.Azur.AzurWorld.petMgr end)
  if not okW or mgr == nil then
    note("找不到游戏的奇波管理器，无法放生")
    return false
  end
  for _, guid in ipairs(group) do
    local key = tostring(guid)
    R.tries[key] = (R.tries[key] or 0) + 1
  end
  installRewardMute()
  R.inflight, R.sentAt = group, t
  local ok, err = pcall(function()
    mgr:ReqRemovePet(group, function(code)
      local cur = S.rel
      if not cur or cur.inflight ~= group then return end
      cur.inflight = nil
      cur.muteUntil = now() + REWARD_MUTE_AFTER
      code = tonumber(code) or 0
      if code == 0 then
        local names = {}
        for _, g in ipairs(group) do names[#names + 1] = cur.names[tostring(g)] or tostring(g) end
        S.stats.released = (S.stats.released or 0) + #group
        note(string.format("已放生 %d 只：%s", #group, table.concat(names, "、")))
      elseif code == 10557 and (cur.group or RELEASE_GROUP) > 1 then
        cur.group = math.max(1, math.floor((cur.group or RELEASE_GROUP) / 2))
        for _, g in ipairs(group) do cur.tries[tostring(g)] = (cur.tries[tostring(g)] or 1) - 1 end
        note(string.format("服务器一次只收更少的奇波，改为每组 %d 只", cur.group))
      else
        note(string.format("放生被拒绝（错误码 %d），这 %d 只稍后重试", code, #group))
      end
    end)
  end)
  if not ok then
    R.inflight = nil
    note("放生请求发送失败：" .. clean(err))
    return false
  end
  return true
end

local CRAFT_GAP = 5
local CRAFT_TIMEOUT = 8

local function craftProductOf(item)
  S.craftProducts = S.craftProducts or {}
  local cached = S.craftProducts[item]
  if cached ~= nil then return cached end
  local mgr = GG("L_ProductManager")
  local found = false
  if mgr then
    local ok, list = pcall(function() return mgr:getQuickProductDataList() end)
    for _, d in pairs(ok and type(list) == "table" and list or {}) do
      if type(d) == "table" and tonumber(d.itemId) == item and tonumber(d.productId) then
        found = {id = tonumber(d.productId), locked = d.isLock == true}
        break
      end
    end
  end
  S.craftProducts[item] = found
  return found
end

local function craftStep(t)
  local C = S.craftState
  if C.inflight then
    if t - C.sentAt < CRAFT_TIMEOUT then return end
    C.inflight = nil
  end
  if t < (C.nextAt or 0) then return end
  C.nextAt = t + CRAFT_GAP
  local item = math.floor(tonumber(S.craftItem) or 0)
  local goal = math.floor(tonumber(S.craftBelow) or 0)
  local bag = world() and world().BagMgr
  if item <= 0 or goal <= 0 or not bag then return end
  local have = 0
  pcall(function() have = tonumber(bag:getItemNumByItemId(item)) or 0 end)
  if have >= goal then C.warned = nil return end
  local product = craftProductOf(item)
  local mgr, store = GG("L_ProductManager"), GG("L_ProductStore")
  if not product or not mgr or not store then
    if not C.warned then note("这种星结卡不能快速生产，自动制卡跳过") C.warned = true end
    return
  end
  if product.locked then
    if not C.warned then note("这种星结卡的配方还没解锁，自动制卡跳过") C.warned = true end
    return
  end
  local okI, idle = pcall(function() return mgr:onIsHadIdleQueueWithFastProduct() end)
  if not okI or idle ~= true then return end   -- 生产队列满了，等它做完
  local making = 0
  pcall(function() making = tonumber(mgr:onGetInFastProductCount(product.id)) or 0 end)
  local need = goal - have - making
  if need <= 0 then return end
  local most = 0
  pcall(function() most = tonumber(mgr:getMaxCanProductNum(product.id)) or 0 end)
  if most <= 0 then
    if not C.warned then note("星结卡材料不足，自动制卡暂停") C.warned = true end
    return
  end
  C.warned = nil
  local amount = math.min(need, most)
  C.inflight, C.sentAt = true, t
  local ok, err = pcall(function()
    store:req_CSProtoSimpleProductStart(product.id, amount, nil, function()
      if S.craftState then S.craftState.inflight = nil end
    end)
  end)
  if not ok then
    C.inflight = nil
    note("制卡请求发送失败：" .. clean(err))
    return
  end
  S.stats.crafted = (S.stats.crafted or 0) + amount
  note(string.format("星结卡 %d 张，少于 %d，开始制作 %d 张", have, goal, amount))
end

-- 每次 tick 调用；返回 true 表示放生还有没处理完的（抓满上限时等它处理完再停）
local function upkeep()
  local t = now()
  S.stats = S.stats or {attempt = 0, ok = 0, fail = 0, last = ""}
  if S.runPetBase == nil then
    S.runPetBase = petRunBase()
    S.rel = {seen = {}, kept = {}, tries = {}, names = {}, group = RELEASE_GROUP}
    S.craftState = {}
  end
  local busy = false
  if S.releaseWeak and t >= (S.rel.nextAt or 0) then
    S.rel.nextAt = t + 1.0
    busy = releaseStep(t)
    S.rel.busy = busy
  elseif S.releaseWeak then
    busy = S.rel.busy or S.rel.inflight ~= nil
  end
  if S.craftAuto then craftStep(t) end
  return busy
end

function S.tick(mode, radius, dexLimit, waitSeconds, weaken, hpPct, allowUnknown, arrived, targets, points, ballFallback, ballOverride, world, tpDelay, capDelay, skipAir, ballList, skipBoss, pointOnce, killNonSpecial, killDexFull, mapUnfilled, requireCatchable, muteToasts, killOthers, killSkipUnfilled, respawnSeconds, verifyCapture, spotRadius, spotStagger, spotAttempts, spotBatch, resumeTimer, autoRelease, autoCraft, releaseThreshold, craftThreshold, killOnFull, killRadius, spotSettleSeconds, recordSpecialOnly, killHits, groupKill)
  local okAll, ret = pcall(function()
    radius = bounded(radius, 25, 1, 120)
    dexLimit = 5   -- 固定 5：图鉴未满模式每物种抓 5 只；指定全图不受限制
    waitSeconds = bounded(waitSeconds, 12, 1, 30)
    weaken = flag(weaken)
    hpPct = bounded(hpPct, 15, 5, 60)
    allowUnknown = flag(allowUnknown)
    -- C++ 传 0/1；字串形式也接受，避免呼叫方改动引数型别后模式静默失效。
    local modeNumber = tonumber(mode)
    if mode == "map" or modeNumber == 1 then mode = "map"
    elseif mode == "dex" or modeNumber == 2 then mode = "dex"
    elseif mode == "list" or modeNumber == 4 then mode = "list"
    elseif mode == "spot" or modeNumber == 5 then mode = "spot"
    elseif mode == "kill" or modeNumber == 6 then mode = "kill"
    else mode = "near" end
    S.mode = mode
    -- Azur: the driver passes nil for an unchanged name list or point text (as Kibo's catch.cpp
    -- does); Kibo's tick then cleared both. Keep the last ones instead, shared with setInputs.
    if targets == nil then targets = S.targetsText or "" end
    S.targetsText = targets
    local nameList = {}
    for item in tostring(targets or ""):gmatch("[^\n]+") do
      item = item:gsub("^%s+", ""):gsub("%s+$", "")
      if #item > 0 then nameList[#nameList + 1] = item end
    end
    S.wanted = nameList
    S.ignoreDex = (mode == "map" or mode == "list")   -- 指定全图 / 名单：不受图鉴上限限制
    if points == nil then points = S.pointsText or "" end
    if points ~= S.pointsText or not S.points then S.pointsText, S.points = points, parsePoints(points) end
    S.respawnSeconds = math.max(0, math.min(7200, num(respawnSeconds, 600)))
    S.verifyCapture = (verifyCapture == nil) or flag(verifyCapture)
    S.spotRadius = bounded(spotRadius, 30, 5, 500)
    S.spotStagger = bounded(spotStagger, 0.5, 0.1, 10)
    S.spotAttempts = math.max(1, math.min(100, math.floor(num(spotAttempts, 10))))
    S.spotBatch = (spotBatch == nil) or flag(spotBatch)
    S.resumeTimer = (resumeTimer == nil) or flag(resumeTimer)
    S.autoRelease = (autoRelease ~= nil) and flag(autoRelease) or false
    S.autoCraft = (autoCraft ~= nil) and flag(autoCraft) or false
    S.releaseThreshold = math.max(0, math.min(600, math.floor(num(releaseThreshold, 550))))
    S.craftThreshold = math.max(0, math.min(999999, math.floor(num(craftThreshold, 200))))
    S.killOnFull = (killOnFull ~= nil) and flag(killOnFull) or false
    S.killRadius = bounded(killRadius, 25, 5, 120)
    S.spotSettleSeconds = bounded(spotSettleSeconds, 10, 2, 60)
    S.recordSpecialOnly = (recordSpecialOnly ~= nil) and flag(recordSpecialOnly) or false
    S.killHits = math.max(1, math.min(64, tonumber(killHits) or 3))
    S.groupKill = (groupKill ~= nil) and flag(groupKill) or false
    if (mode == "spot" or mode == "kill") and (S.spotPointsText ~= points or not S.spotPoints) then
      S.spotPointsText = points
      S.spotPoints = {}
      for line in tostring(points or ""):gmatch("[^\n]+") do
        local x, y, z = line:match("^P|([^|]*)|([^|]*)|([^|]*)$")
        local px, py, pz = tonumber(x), tonumber(y), tonumber(z)
        if px and py and pz then S.spotPoints[#S.spotPoints + 1] = {x = px, y = py, z = pz} end
      end
    end
    S.waitPoint = nil
    if mode == "list" then
      for line in tostring(points or ""):gmatch("[^\n]+") do
        local x, y, z = line:match("^W|([^|]*)|([^|]*)|([^|]*)$")
        local px, py, pz = tonumber(x), tonumber(y), tonumber(z)
        if px and py and pz then S.waitPoint = {x = px, y = py, z = pz} end
      end
    end
    S.ballFallback = tonumber(ballFallback) or 0
    local nextBallOverride = tonumber(ballOverride) or 0
    if nextBallOverride ~= S.ballOverride then S.ballCache, S.cardProbe = nil, nil end
    S.ballOverride = nextBallOverride
    S.tpDelay = bounded(tpDelay, 1.5, 0, 15)
    S.capDelay = bounded(capDelay, 3, 0, 60)
    S.skipAir = flag(skipAir)
    S.skipBoss = skipBoss == nil or flag(skipBoss)
    S.radius = radius
    -- 指定全图模式不受“图鉴次数上限”约束（使用者点名要抓的就必须抓）
    S.ignoreDex = (mode == "map" or mode == "list")
    S.pointOnce = pointOnce == nil or flag(pointOnce)
    S.enabled = true   -- 走到这里说明 C++ 正在驱动捕捉；快照据此决定是否允许扫描
    applyDamageText()
    -- 单次捕捉上限：从本次开始运行起计数，抓满后让 C++ 停止（S.captureLimit 由 C++ 每次 tick 前写入，0 = 不限）。
    S.stats = S.stats or {attempt = 0, ok = 0, fail = 0, last = ""}
    if S.runOkBase == nil then S.runOkBase = S.stats.ok or 0 end
    S.runCaught = math.max(0, (S.stats.ok or 0) - S.runOkBase)
    local limit = math.floor(tonumber(S.captureLimit) or 0)
    local capStage = S.cap and S.cap.stage
    local capBusy = capStage == "card" or capStage == "pet" or capStage == "refund"   -- 星结请求还没走完
    -- 自动放生/制卡（星结请求在路上时不插队）；放生还没处理完时不因上限停下
    local upkeepBusy = false
    if not capBusy then
      local okU, res = pcall(upkeep)
      if okU then upkeepBusy = res == true else note("放生/制卡出错：" .. clean(res)) end
    end
    if limit > 0 and S.runCaught >= limit and not capBusy and not upkeepBusy then
      local msg = string.format("本次已捕捉 %d 只，达到单次捕捉上限 %d，已停止", S.runCaught, limit)
      note(msg)
      return "stop|" .. msg
    end
    S.killNonSpecial = flag(killNonSpecial)
    S.killDexFull = flag(killDexFull)
    S.mapUnfilled = flag(mapUnfilled)
    S.requireCatchable = (requireCatchable == nil) or flag(requireCatchable)
    S.muteAllToasts = (muteToasts == nil) or flag(muteToasts)
    S.killOthers = flag(killOthers)
    S.killSkipUnfilled = (killSkipUnfilled == nil) or flag(killSkipUnfilled)
    -- 找不到可屏蔽的弹窗介面时（例如日服名字不同），每 60 秒才重试一次
    -- 试 3 次都找不到就本次不再找（每次查找要卡一两百毫秒）
    if not S.toastFiltered and (S.toastTries or 0) < 3 and now() >= (S.toastRetryAt or 0) then
      S.toastTries = (S.toastTries or 0) + 1
      S.toastRetryAt = now() + 60
      installToastFilter()
    end
    local worldNow = tonumber(world) or 0
    if worldNow > 0 and S.world and S.world ~= worldNow then
      -- 换图：上一张图的 visited 不能沿用到新图。
      S.visited = {}
      S.flagsCache = {}
      S.staticCache = {}
      S.killedSet = {}
      S.spotScanJob = nil
      S.nearMark = {}
      S.tpDone = {}
      S.tpLog = {}
      S.failCount = {}
      S.dexCache = {}
      S.scanCache = {}
      S.scanJob = nil
      S.snapCache = {}
      S.uiRows = nil
      S.target = nil
      S.phase = "idle"
      S.arrived_at = nil
    end
    if worldNow > 0 then S.world = worldNow end

    -- 1) 进行中的星结协议优先：只观察回包，绝不重复提交。
    local cap = captureState()
    local timeout = advanceCapture()
    if timeout then return "ERR|" .. clean(timeout) end
    if cap.stage == "card" or cap.stage == "pet" or cap.stage == "over" or cap.stage == "refund" then
      return "busy|星结协议：" .. tostring(cap.stage)
    end
    if cap.stage == "failed" then
      note("星结失败：" .. tostring(cap.error or "未知原因"))
      S.uiRows = scanNear(60)
      S.dexCache = {}
      local why = cap.error or "星结失败"
      S.capture_after = now() + (S.capDelay or 0)
      if cap.uuid then S.cooldown[tostring(cap.uuid)] = now() + 10 end
      cap.stage = "idle"
      phaseReset()
      return "ERR|" .. clean(why)
    end
    if cap.stage == "done" then
      S.capture_after = now() + (S.capDelay or 0)
      local success = cap.success
      local why = cap.error
      if success and mode == "list" and S.verifyCapture and cap.uuid then
        local r = cap.row or {}
        S.verify = {
          uuid = tostring(cap.uuid), entity_id = r.entity_id, name = r.name or "",
          pet_id = r.pet_id, before = cap.dex_before or 0,
          deadline = now() + 8,
        }
        cap.stage = "idle"
        phaseReset()
        return "busy|已提交星结，等待确认是否真的抓到"
      end
      if cap.uuid then
        local key = tostring(cap.uuid)
        S.failCount = S.failCount or {}
        if success then
          S.cooldown[key] = now() + 3
          S.failCount[key] = nil
          S.visited["e" .. key] = true
          S.retry = nil
          S.uiRows = scanNear(60)
        else
          local tries = (S.failCount[key] or 0) + 1
          S.failCount[key] = tries
          local fatal = (why or ""):find("不可星结", 1, true) or (why or ""):find("不可捕捉", 1, true)
                        or (why or ""):find("无法星结", 1, true)
          if fatal then
            S.visited["e" .. key] = true
            S.failCount[key] = nil
            note("伺服器判定不可星结，放弃该目标")
          elseif tries < 5 then
            -- 锁定这只：等「两次捕捉间隔」后原地重试，不切换目标
            S.retry = {
              uuid = key,
              entity_id = cap.row and cap.row.entity_id or nil,
              name = cap.row and cap.row.name or "",
              at = now() + (S.capDelay or 3),
              tries = tries,
            }
          else
            S.cooldown[key] = now() + (S.capDelay or 3)
            S.visited["e" .. key] = true           -- 连续 3 次失败才放弃
            S.failCount[key] = nil
          end
        end
      end
      -- 无论成功失败都清空图鉴快取：下一次扫描改用伺服器最新次数，
      -- 否则列表会停留在旧值（之前 TTL 60 秒，看起来像“不刷新”）。
      S.dexCache = {}
      cap.stage = "idle"
      phaseReset()
      S.stats = S.stats or {attempt = 0, ok = 0, fail = 0, last = ""}
      if success then
        S.stats.ok = (S.stats.ok or 0) + 1
        if cap.row and cap.row.special then
          S.specialStats = S.specialStats or {}
          S.specialStats[cap.row.special] = (S.specialStats[cap.row.special] or 0) + 1
        end
        return "idle|星结成功"
      end
      S.stats.fail = (S.stats.fail or 0) + 1
      S.stats.last = clean(why or "星结未成功")
      return "ERR|" .. clean(why or "星结未成功")
    end

    -- 名单模式：复核上一次星结是否真的成功（伺服器可能假成功）
    if S.verify then
      local v = S.verify
      local handle
      pcall(function() handle = entityManager().GetEntity(v.entity_id) end)
      local _, d = entityOf(handle)
      local stillThere = d ~= nil and tostring(d.UUID) == v.uuid
      local hp = 0
      if d then pcall(function() hp = tonumber(d.aliveProperty.hp) or 0 end) end
      local dexNow
      if v.pet_id and tonumber(v.pet_id) and tonumber(v.pet_id) > 0 and (v.before or 0) > 0 then
        S.dexCache = S.dexCache or {}
        S.dexCache["p" .. tostring(v.pet_id)] = nil
        local ok, counted = pcall(dexCount, tonumber(v.pet_id), handle)
        if ok then dexNow = counted end
      end
      local dexOk = dexNow ~= nil and (v.before or 0) > 0 and dexNow > (v.before or 0)
      local confirmed = dexOk or (not stillThere) or hp <= 0
      if confirmed then
        S.verify = nil
        S.visited["e" .. v.uuid] = true
        S.stats = S.stats or {attempt = 0, ok = 0, fail = 0, last = ""}
        S.stats.ok = (S.stats.ok or 0) + 1
        S.failCount = S.failCount or {}
        S.failCount[v.uuid] = nil
        note("确认抓到：" .. tostring(v.name or "") .. (dexOk and "（图鉴 +1）" or ""))
        return "idle|星结成功"
      end
      if now() < (v.deadline or 0) then
        return string.format("busy|等待确认抓捕结果：%s", tostring(v.name or ""))
      end
      S.verify = nil
      local key = v.uuid
      S.failCount = S.failCount or {}
      local tries = (S.failCount[key] or 0) + 1
      S.failCount[key] = tries
      if tries < 5 then
        S.retry = {
          uuid = key, entity_id = v.entity_id, name = v.name or "",
          at = now() + (S.capDelay or 3), tries = tries,
        }
        note(string.format("未确认抓到 %s，重试第 %d 次", tostring(v.name or ""), tries))
        return "ERR|未确认抓捕成功，重试 " .. tostring(v.name or "")
      end
      S.visited["e" .. key] = true
      S.failCount[key] = nil
      note("多次未确认，跳过：" .. tostring(v.name or ""))
      return "ERR|多次未确认抓捕，跳过 " .. tostring(v.name or "")
    end
    -- 2) 基础状态
    local origin = playerPosition()
    if not origin then return "idle|尚未进入大世界" end
    local em = entityManager()
    local me, md = entityOf(em.ControllingHeroEntity)
    if not md then me, md = entityOf(em.MainPlayer) end
    if not md then return "idle|等待玩家实体" end

    -- 到达后实体 id 可能已变化：丢弃旧目标重新选择。
    if S.dexReflow and now() >= S.dexReflow.at then
      local petId = S.dexReflow.petId
      S.dexCache = S.dexCache or {}
      S.dexCache["p" .. tostring(petId)] = nil
      local value = dexCount(petId, nil)
      if value and value > (S.dexReflow.before or 0) then
        if S.dexReflow.row then S.dexReflow.row.after = value end
        S.dexReflow = nil
      else
        S.dexReflow.tries = (S.dexReflow.tries or 0) + 1
        if S.dexReflow.tries >= 5 then
          S.dexReflow = nil
        else
          S.dexReflow.at = now() + 1
        end
      end
    end
    if arrived and mode == "list" then
      if S.listWaitPending then
        S.listWaitPending = false
        S.listWaitReached = true
      elseif (S.listT0 or 0) <= 0 then
        S.listT0 = now()
      end
    end
    if arrived then
      -- 传送结束（成功或超时）都把这个点位记为已访问，避免在同一处反复传送。
      if S.target and S.target.object_id and S.pointOnce ~= false then S.visited[pointKey(S.target)] = true end
      -- 活体目标：标记“已传送过”，避免再次把它当瞬移目标；但不禁用捕捉。
      if S.target and S.target.uuid and not S.target.object_id then
        S.tpDone = S.tpDone or {}
        S.tpDone["e" .. tostring(S.target.uuid)] = true
      end
      -- 如果“到达”之后离它还是很远，说明这次传送没成功（被拒/超时），
      -- 必须放弃这只，否则会在同一个目标上反复瞬移（尝试数永远是 0）。
      if S.target and S.target.uuid and not S.target.object_id then
        local here = playerPosition()
        if here and distance(here, S.target) > ARRIVE_RADIUS + 2 then
          S.visited["e" .. tostring(S.target.uuid)] = true
          S.transportFails = (S.transportFails or 0) + 1
          note("传送未到位，放弃目标：" .. tostring(S.target.name or ""))
        end
      end
      -- 注意：活体目标这里不能标记已访问，否则落地后它会被跳过、永远不抓。
      -- 活体的 visited 只在“捕捉成功”或“连续失败 5 次放弃”时才写。
      -- 记录“传送到过哪些点”（点位名 + 座标，最多 200 条）
      do
        local point = S.target or {}
        S.tpCount = (S.tpCount or 0) + 1
        S.tpLog = S.tpLog or {}
        table.insert(S.tpLog, 1, string.format("%s @ %.0f,%.0f",
          tostring(point.name or "点位"), tonumber(point.x) or 0, tonumber(point.z) or 0))
        while #S.tpLog > 200 do table.remove(S.tpLog) end
      end
      -- 站在这个点上时，6m 内的奇波都视为已传送（同一批不用逐个再跳）
      -- 路线/击杀模式有自己的分帧扫描，这里不再额外同步扫描
      local spotLike = (mode == "spot" or mode == "kill")
      if not spotLike then
        local origin = playerPosition()
        if origin then
          S.nearMark = S.nearMark or {}
          S.forcedSpecial = S.forcedSpecial or {}
          S.uiRows = scanNear(60)   -- 落地扫一次：介面列表就以这次为准
          if now() >= (S.arriveNoteAt or 0) then
            S.arriveNoteAt = now() + 5
            local rows = S.uiRows or {}
            local best
            for _, r in ipairs(rows) do
              if not best or (r.distance or 9e9) < (best.distance or 9e9) then best = r end
            end
            note(string.format("到达 %s：附近 %d 只%s", tostring(S.target and S.target.name or "点位"), #rows,
              best and string.format("（最近 %s %.1fm dex=%s special=%s）", tostring(best.name or "?"),
                best.distance or 0, tostring(best.dex), tostring(best.special)) or "（空）"))
            local pet, wantDex = S.target and tonumber(S.target.pet) or 0, nil
            if pet > 0 then wantDex = dexCount(pet) end
            note(string.format("点位期望 pet=%d dex=%s kind=%s", pet, tostring(wantDex), tostring(S.target and S.target.kind or "")))
          end
          local pointKind = starKind(S.target and S.target.name or nil)
          for _, near in ipairs(scanNear(12)) do
            if (near.distance or 999) <= 6 and near.uuid then
              S.nearMark["e" .. tostring(near.uuid)] = true
              if pointKind then S.forcedSpecial[near.entity_id] = pointKind end
            end
          end
        end
      end
      -- A spawn point usually shows nothing until AOI has loaded it, and leaving at once meant the
      -- route never made a single attempt. Stay a moment when the arrival was a point and it is empty.
      if not spotLike and S.target and S.target.object_id and #scanNear(12) == 0 then
        S.arriveWait = now() + (S.spotSettleSeconds or 10)   -- 与路线模式共用「到点后等奇波加载」设置
        -- A filtered route can land on points that never hold a creature (habitat markers): after a
        -- few empty arrivals, sweep the whole map again instead of insisting on the species names.
        S.emptyPoints = (S.emptyPoints or 0) + 1
      else
        S.arriveWait = nil
        S.emptyPoints = 0
      end
      S.target = nil
      S.phase = "idle"
      S.weakenHits = 0
      S.arrived_at = now()
      S.teleport_after = now() + (S.tpDelay or 0)
    end
    if S.teleport_after and now() < S.teleport_after then
      return string.format("busy|已到达，等待瞬移延迟 %.1fs", S.teleport_after - now())
    end

    if S.enableCheck then
      S.enableCheck = false
      if S.killOnFull and mode == "spot" and petBoxCount() >= (S.releaseThreshold or 550) then
        return "killmode|0|奇波数量达到阈值，直接转杀怪"
      end
    end
    -- 记录点模式走独立状态机（到点等载入 + 批次投掷）
    if mode == "spot" or mode == "kill" then
      S.killMode = (mode == "kill")
      return spotTick(origin, nameList)
    end

    -- 3) 打残（BOSS 不可直接捕捉）
    if S.phase == "weaken" and S.target then
      local h = em.GetEntity(S.target.entity_id)
      local _, d = entityOf(h)
      if not d then
        S.target = nil
        S.phase = "idle"
      else
        if tryCatchable(h, me) then
          S.phase = "acquire"
        else
          local pct = hpPercent(d, CS.Lens.Gameplay.Utility.MyFloatUtility)
          if pct and pct <= hpPct then
            S.cooldown[S.target.uuid] = now() + 10
            S.target = nil
            S.phase = "idle"
            return "ERR|目标血量已低于打残阈值但仍不可捕捉，换下一个"
          end
          if now() >= (S.nextWeaken or 0) then
            S.nextWeaken = now() + WEAKEN_INTERVAL
            S.weakenHits = (S.weakenHits or 0) + 1
            if S.weakenHits > MAX_WEAKEN_HITS then
              S.cooldown[S.target.uuid] = now() + 10
              S.target = nil
              S.phase = "idle"
              return "ERR|打残次数超限，换下一个目标"
            end
            local okHit, hitErr = pcall(hitOnce, h, me, d, S.refl)
            if not okHit then
              S.target = nil
              S.phase = "idle"
              return "ERR|打残失败：" .. clean(hitErr)
            end
          end
          return "busy|打残 " .. tostring(S.target.name or "") .. "（第 " .. tostring(S.weakenHits or 0) .. " 次）"
        end
      end
    end

    -- 3.5) 捕捉冷却期间原地等待，不要急著瞬移（否则冷却还没结束就已经飞到下一个点）
    if now() < (S.capture_after or 0) and (S.phase == "idle" or S.phase == "acquire") then
      return string.format("busy|等待捕捉间隔 %.1fs", S.capture_after - now())
    end

    -- 3.5) 秒杀任务优先：非特殊个体 / 图鉴已满的怪
    if S.killing then
      local state = killStep()
      if state == "hitting" then
        return string.format("busy|秒杀 %s（已打 %d 段）", S.killing.name or "", S.killing.tries)
      end
      local finished = S.killing and S.killing.name or ""
      S.killing = nil
      if state == "dead" then
        S.killCount = (S.killCount or 0) + 1
        -- 杀掉之后把脚下的刷新点也标记掉，避免又瞬移回这个位置继续空转
        local here = playerPosition()
        if here then
          for _, point in ipairs(S.points or {}) do
            if distance(here, point) <= 12 then S.visited[pointKey(point)] = true end
          end
        end
        if finished ~= "" then note("已秒杀：" .. finished .. "（累计 " .. tostring(S.killCount) .. "）") end
      end
    end

    -- 3.6) 有挂起的重试目标：原地等间隔后重试同一只，绝不切换目标
    if S.retry then
      if now() < S.retry.at then
        return string.format("busy|等待重试 %s（第 %d/5 次）%.1fs", S.retry.name, S.retry.tries, S.retry.at - now())
      end
      local handle
      pcall(function() handle = entityManager().GetEntity(S.retry.entity_id) end)
      local fresh = handle and rowFromHandle(handle, origin, true)
      if fresh then
        fresh.dex = fresh.dex or 0
        S.target = fresh
        S.retry = nil
        S.phase = (fresh.distance or 0) > ARRIVE_RADIUS and "idle" or "acquire"
        if S.phase == "idle" then
          return string.format("goto|%.2f|%.2f|%.2f", fresh.x, fresh.y, fresh.z)
        end
      else
        -- 实体已经不在了：放弃这次重试
        S.retry = nil
      end
    end

    -- 4) 选择目标：先看半径内已载入的活体，再退到全图点位
    if S.phase == "idle" or not S.target then
      -- Hold at a freshly reached point long enough for the creature to appear.
      if S.arriveWait then
        if now() < S.arriveWait then
          return string.format("busy|到达点位，等待载入 %.1fs", S.arriveWait - now())
        end
        S.arriveWait = nil
      end
      local row
      -- 杀戮名单：附近已载入的杀戮目标先击杀（闪光和特殊个体不杀）
      if #(S.killWanted or {}) > 0 then
        local reach = mode == "map" and math.max(radius, 120) or radius
        local nearby, scanError = scanNear(reach)
        if scanError then return "ERR|" .. clean(scanError) end
        if S.scanJob then return "busy|正在扫描附近奇波" end
        S.killedSet = S.killedSet or {}
        local victim
        for _, candidate in ipairs(nearby) do
          local key = tostring(candidate.uuid)
          if candidate.name_known and not candidate.special and killListed(candidate.name, candidate.pet_id)
             and not S.killedSet[key] and (not victim or (candidate.distance or 0) < (victim.distance or 0))
             and rowStillAlive(candidate) then
            victim = candidate
          end
        end
        if victim then
          S.killedSet[tostring(victim.uuid)] = true
          S.killing = {entity_id = victim.entity_id, name = victim.name, tries = 0, hp0 = victim.hp}
          note(string.format("开始击杀 %s（杀戮名单）", tostring(victim.name or "")))
          if (victim.distance or 0) > 20 then
            return string.format("goto|%.2f|%.2f|%.2f", victim.x, victim.y, victim.z)
          end
          return string.format("busy|击杀 %s", tostring(victim.name or ""))
        end
      end
      if mode == "map" then
        if #nameList == 0 and #(S.killWanted or {}) == 0 then return "idle|请先在「目标」页新增要捕捉或击杀的奇波" end
        -- 指定全图只抓“你点名的”奇波：先在同名活体里挑（特殊个体优先 → 未满优先 → 最近），
        -- 不再把未选中的奇波当目标。
        local function matchesWanted(candidate)
          return captureListed(candidate.name, candidate.pet_id)
        end
        local nearby, scanError = scanNear(math.max(radius, 120))
        if scanError then return "ERR|" .. clean(scanError) end
        if S.scanJob then return "busy|正在扫描附近奇波" end
        local namedRows = {}
        for _, candidate in ipairs(nearby) do
          local key = candidate.uuid and ("e" .. tostring(candidate.uuid)) or nil
          -- 点名目标 + 特殊个体（闪光/异色/星彩）都抓；其它未选中的普通奇波不抓
          local captured = candidate.uuid and S.visited["e" .. tostring(candidate.uuid)]
          if (matchesWanted(candidate) or candidate.special)
             and not captured and not (candidate.boss and S.skipBoss) then
            namedRows[#namedRows + 1] = candidate
          end
        end
        -- ① 同名里的特殊个体优先抓
        for _, candidate in ipairs(namedRows) do
          if candidate.special and not entityBlocked(candidate)
             and (not row or (candidate.distance or 0) < (row.distance or 0)) then row = candidate end
        end
        -- ② 开关开启时：同名里“非特殊”的直接秒杀（优先于抓未满/任意同名）
        if not row and S.killNonSpecial then
          local victim
          S.killedSet = S.killedSet or {}
          for _, candidate in ipairs(namedRows) do
            local captured = candidate.uuid and S.visited["e" .. tostring(candidate.uuid)]
            if not candidate.special and not captured and not S.killedSet[tostring(candidate.uuid)]
               and (not victim or (candidate.distance or 0) < (victim.distance or 0))
               and rowStillAlive(candidate) then victim = candidate end
          end
          if victim then
            S.killedSet[tostring(victim.uuid)] = true
            S.killing = {entity_id = victim.entity_id, name = victim.name, tries = 0, hp0 = victim.hp}
            note(string.format("开始秒杀 %s（HP %s）", tostring(victim.name or ""), tostring(victim.hp or 0)))
            if (victim.distance or 0) > 20 then
              return string.format("goto|%.2f|%.2f|%.2f", victim.x, victim.y, victim.z)
            end
            return string.format("busy|秒杀非特殊个体 %s", tostring(victim.name or ""))
          end
        end
        -- ③ 其余情况：抓未满的 / 任意同名
        if not row then
          for _, candidate in ipairs(namedRows) do
            local open = candidate.dex == nil or candidate.dex < 5
            if open and not entityBlocked(candidate)
               and (not row or (candidate.distance or 0) < (row.distance or 0)) then row = candidate end
          end
        end
        if not row then
          for _, candidate in ipairs(namedRows) do
            if not entityBlocked(candidate) then row = candidate; break end
          end
        end
        -- 开关：指定全图时也顺手抓“图鉴未满”的其它奇波
        if not row and S.mapUnfilled then
          row = pickUnfilled(math.max(radius, 60), 5, allowUnknown)
        end
        -- 开关：指定全图里秒杀“非目标 + 非特殊”的其它个体（图鉴满的自然也在内）
        if not row and S.killOthers then
          local victim
          for _, candidate in ipairs(scanNear(math.max(radius, 60))) do
            local isNamed = captureListed(candidate.name, candidate.pet_id)
            local dexFull = candidate.dex ~= nil and candidate.dex >= 5
            local keepBecauseUnfilled = S.killSkipUnfilled and not dexFull
            local captured = candidate.uuid and S.visited["e" .. tostring(candidate.uuid)]
            local killThis = (not candidate.special) and (not captured)
                             and (not (candidate.boss and S.skipBoss))
                             and (not isNamed)             -- 点名的预设不杀
                             and (not keepBecauseUnfilled) -- 图鉴没满的预设不杀
                             and not (S.killedSet or {})[tostring(candidate.uuid)]  -- 打过的不再重复选
            if killThis and (not victim or (candidate.distance or 0) < (victim.distance or 0))
               and rowStillAlive(candidate) then
              victim = candidate
            end
          end
          if victim then
            S.killedSet = S.killedSet or {}
            S.killedSet[tostring(victim.uuid)] = true
            S.killing = {entity_id = victim.entity_id, name = victim.name, tries = 0, hp0 = victim.hp}
            note(string.format("开始秒杀 %s（HP %s）", tostring(victim.name or ""), tostring(victim.hp or 0)))
            if (victim.distance or 0) > 20 then
              return string.format("goto|%.2f|%.2f|%.2f", victim.x, victim.y, victim.z)
            end
            return string.format("busy|秒杀 %s", tostring(victim.name or ""))
          end
        end
        if not row then
          local travel = {}
          for _, n in ipairs(nameList) do travel[#travel + 1] = n end
          for _, n in ipairs(S.killWanted or {}) do travel[#travel + 1] = n end
          row = pickPoint(travel, origin)
        end
        if not row then
          -- 还没有同名点位：退到“任意未访问点位”，全图挨个瞬移过去找
          row = pickPoint({}, origin, nil, true)   -- 指定全图漫游时只走刷新点/栖息区
        end
        if not row then
          if #(S.points or {}) > 0 and now() >= (S.rescan_at or 0) then
            S.visited = {}
            S.rescan_at = now() + 5
            return string.format("rescan|目标点位已走完（上一轮 %d 个），重新扫描全图", #(S.points or {}))
          end
          return string.format("idle|全图点位都走过了（%d 个），重新扫描中", #(S.points or {}))
        end
      elseif mode == "list" then
        if #nameList == 0 then return "idle|名单模式：请先在“附近奇波”里新增要抓的奇波名称" end
        local function wanted(candidate)
          return captureListed(candidate.name, candidate.pet_id)
        end
        -- 名单模式：只抓名单里的奇波，先活体后点位；不秒杀、不巡逻全图。
        local best, bestDistance
        for _, candidate in ipairs(scanNear(math.max(radius, 120))) do
          local captured = candidate.uuid and S.visited["e" .. tostring(candidate.uuid)]
          if wanted(candidate) and not captured and not entityBlocked(candidate) and not candidate.beast
             and not (candidate.boss and S.skipBoss) then
            if not bestDistance or (candidate.distance or 0) < bestDistance then
              best, bestDistance = candidate, candidate.distance or 0
            end
          end
        end
        row = best
        if not row then row = pickPoint(nameList, origin) end
        if not row then
          -- 名单里的目标都处理完了：先去待机点，再按 t0 + 刷新秒数等待
          local wp = S.waitPoint
          if wp and not S.listWaitReached then
            if not S.listWaitPending then
              S.listWaitPending = true
              return string.format("goto|%.2f|%.2f|%.2f", wp.x, wp.y, wp.z)
            end
            return "busy|前往待机点"
          end
          if (S.listT0 or 0) <= 0 then
            return "wait|60|名单模式：没有匹配到名单内的点位，60 秒后重试"
          end
          local seconds = math.floor((S.listT0 or now()) + (S.respawnSeconds or 600) - now())
          S.visited = {}
          S.listT0 = 0
          S.listWaitReached = false
          S.listWaitPending = false
          if seconds > 0 then
            return string.format("wait|%d|名单模式：本轮完成，原地待机等待刷新", seconds)
          end
          return "rescan|名单模式：本轮完成，立即开始下一轮"
        end
      else
        local nearby, scanError = scanNear(radius)
        if scanError then return "ERR|" .. clean(scanError) end
        if S.scanJob then return "busy|正在扫描附近奇波" end
        if S.killDexFull then
          for _, candidate in ipairs(nearby) do
            local key = candidate.uuid and ("e" .. tostring(candidate.uuid)) or nil
            if candidate.dex ~= nil and candidate.dex >= dexLimit
               and not (key and S.visited[key]) and not candidate.special
               and (candidate.distance or 999) <= 20 then
              S.killing = {entity_id = candidate.entity_id, name = candidate.name, tries = 0}
              S.visited["e" .. tostring(candidate.uuid)] = true
              return string.format("busy|秒杀图鉴已满 %s（%d/%d）", tostring(candidate.name or ""), candidate.dex, dexLimit)
            end
          end
        end
        local live = pickSpecial(radius)
        local detail
        if not live then live, scanError, detail = pickNear(radius, dexLimit, allowUnknown, weaken) end
        if scanError then return "ERR|" .. clean(scanError) end
        if not live and detail and now() >= (S.whyNoteAt or 0) then
          S.whyNoteAt = now() + 5
          note("无可抓目标：" .. tostring(detail))
        end
        if not live and mode == "dex" then
          -- 半径内没有未满的：先扩一圈（最多 2 倍半径）找，避免为了远处的点位放弃眼前的目标
          live = pickNear(math.min(radius * 2, 120), dexLimit, allowUnknown, weaken)
        end
        row = live
        if not row then
          -- 半径内没有可抓的（包括图鉴已满），就退到全图最近的未访问点位，
          -- 不再因为“25m 内没有”而停在原地。
          -- One blind sweep after a streak of empty points, then back to the filtered route: a sticky
          -- fallback would turn the whole session into the old map-wide wandering.
          local blind = (S.emptyPoints or 0) >= 3
          if blind then S.emptyPoints = 0 end
          local wanted
          if mode == "near" then
            -- 附近模式只去捕捉名单里的奇波的刷新点；名单为空就原地只抓闪光/特殊个体
            if #nameList == 0 then
              phaseReset()
              return "idle|附近模式：捕捉名单为空，只抓附近的闪光和特殊个体"
            end
            wanted = nameList
          else
            wanted = blind and nil or unfilledPointNames(dexLimit)
          end
          if wanted then
            if #wanted == 0 then
              phaseReset()
              return string.format("idle|图鉴未满的物种没有剩余点位（点位 %d 个）", #(S.points or {}))
            end
            row = pickPoint(wanted, origin, radius)
          else
            row = pickPoint({}, origin, radius)
          end
          if not row then
            phaseReset()
            -- 一轮点位已经全部访问过：清空 visited 并请求重新扫描，形成
            -- “扫描 → 按远近依次瞬移 → 扫完再扫一次”的回圈。
            if #(S.points or {}) > 0 and now() >= (S.rescan_at or 0) then
              S.visited = {}
              S.rescan_at = now() + 20
              return string.format("rescan|点位已走完（上一轮 %d 个），重新扫描全图", #(S.points or {}))
            end
            if mode == "dex" then
              return string.format("idle|全图图鉴未满的目标已走完（点位 %d 个）", #(S.points or {}))
            end
            return string.format("idle|没有需要捕捉的奇波（%s；点位 %d 个）",
              detail or "无候选", #(S.points or {}))
          end
        end
      end
      S.target = row
      if (row.distance or 0) > ARRIVE_RADIUS then
        if now() < (S.next_tp_at or 0) then
          return string.format("busy|等待瞬移间隔 %.1fs", S.next_tp_at - now())
        end
        S.next_tp_at = now() + (S.tpDelay or 0)
        S.phase = "travel"
        return string.format("goto|%.2f|%.2f|%.2f", row.x, row.y, row.z)
      end
      if not row.uuid then S.visited[pointKey(row)] = true end
      S.phase = "acquire"
    end

    -- 5) 提交星结：活体目标直接校验；点位目标先按名称（或最近可用）找实体
    local row = S.target
    if not row then return "idle" end
    if not row.uuid or row.object_id then
      -- 点位来自已载入活体（id<0 = -entityId）时直接定位，避免再依赖一次实体扫描。
      if row.object_id and row.object_id < 0 then
        local direct = em.GetEntity(-row.object_id)
        local live = direct and rowFromHandle(direct, origin, true)
        if live and live.catchable ~= false and not live.beast then
          if S.mode ~= "map" or nameAllowed(live.name, live.pet_id) or live.special then
            S.target = live
            S.visited[pointKey(row)] = true
            row = live
          else
            -- 指定全图：这个点位上的怪不是点名目标，跳过
            S.visited[pointKey(row)] = true
            S.target = nil
            S.phase = "idle"
            return "idle|点位上的奇波不是指定目标，继续寻找"
          end
        end
      end
      if not row.uuid or row.object_id then
      -- 静态刷新点是一整片区域，落地后用更大的半径找实体；活体点位不需要。
      local rows = scanNear(math.max(radius + 40, 120))
      if S.scanJob then return "busy|正在扫描附近奇波" end
      local match
      if #nameList > 0 then
        for _, candidate in ipairs(rows) do
          if candidate.name_known and not candidate.beast then
            if captureListed(candidate.name, candidate.pet_id) then match = candidate end
          end
          if match then break end
        end
      else
        for _, candidate in ipairs(rows) do
          local full = (not S.ignoreDex) and candidate.dex ~= nil and candidate.dex >= dexLimit
          if not full and not candidate.beast and (candidate.catchable or not candidate.boss) then match = candidate; break end
        end
        if not match then
          for _, candidate in ipairs(rows) do
            local full = (not S.ignoreDex) and candidate.dex ~= nil and candidate.dex >= dexLimit
            if not full and candidate.boss and weaken then match = candidate; break end
          end
        end
      end
      if not match then
        if now() - (S.arrived_at or 0) < 1.5 then return "busy|等待奇波载入" end
        S.visited[pointKey(row)] = true
        S.target = nil
        S.phase = "idle"
        return "idle|点位附近没有可捕捉的奇波，标记已访问"
      end
      S.target = match
      S.visited[pointKey(row)] = true
      row = match
      end
    end
    local h = em.GetEntity(row.entity_id)
    local _, d = entityOf(h)
    if not d or tostring(d.UUID) ~= tostring(row.uuid) then
      S.target = nil
      S.phase = "idle"
      return "idle|目标实体已变化，重新搜寻"
    end
    local catchable = tryCatchable(h, me)
    if not catchable and (row.beast or entityStatic(row.entity_id, d).beast) then
      S.visited["e" .. tostring(row.uuid)] = true
      S.target = nil
      S.phase = "idle"
      return string.format("idle|%s 是凶兽（不能捕捉的敌怪），跳过", tostring(row.name or ""))
    end
    if not catchable and not row.special and S.requireCatchable ~= false then
      S.visited["e" .. tostring(row.uuid)] = true
      S.target = nil
      S.phase = "idle"
      return string.format("idle|客户端判定不可星结，跳过 %s", tostring(row.name or ""))
    end
    if not catchable and row.boss then
      if weaken then
        S.phase = "weaken"
        S.weakenHits = 0
        S.nextWeaken = 0
        return "busy|BOSS 不可捕捉，开始打残"
      end
      S.cooldown[row.uuid] = now() + 8
      S.target = nil
      S.phase = "idle"
      return "idle|BOSS 需打残，已跳过"
    end
    local current = rowFromHandle(h, origin)
    if current then S.target = current end

    if not S.ignoreDex and not S.target.special and S.target.pet_id and S.target.pet_id > 0 then
      local fresh = dexCount(S.target.pet_id, handleOf(S.target))
      if fresh and fresh >= dexLimit then
        S.visited[pointKey(S.target)] = true
        S.target = nil
        S.phase = "idle"
        return string.format("idle|图鉴已满（%d/%d），跳过", fresh, dexLimit)
      end
    end
    if now() < (S.capture_after or 0) then
      return string.format("busy|等待捕捉间隔 %.1fs", S.capture_after - now())
    end
    local okBegin, beginErr = beginCapture(S.target, waitSeconds)
    if not okBegin then
      if S.target.uuid then
        S.failCount = S.failCount or {}
        local key = tostring(S.target.uuid)
        local tries = (S.failCount[key] or 0) + 1
        S.failCount[key] = tries
        if tries < 5 then
          S.retry = {
            uuid = key,
            entity_id = S.target.entity_id,
            name = S.target.name or "",
            at = now() + (S.capDelay or 3),
            tries = tries,
          }
        else
          S.cooldown[S.target.uuid] = now() + (S.capDelay or 3)
          S.visited["e" .. key] = true               -- 连续 3 次失败才放弃
          S.failCount[key] = nil
        end
      end
      S.target = nil
      S.phase = "idle"
      return "ERR|" .. clean(beginErr)
    end
    return "busy|提交星结：" .. tostring(S.target.name or "")
  end)
  if okAll then return ret end
  return "ERR|" .. clean(ret)
end
S.tick = profWrap("S.tick", S.tick)

function S.snapshot()
  local okAll, ret = pcall(function()
    local origin = playerPosition()
    local rows = {}
    local err
    if origin then
      -- 介面列表只在“事件”上刷新：瞬移落地 / 捕捉结束 / 换图 / 手动刷新 / 首次为空。
      rows = S.uiRows or {}
      local spotRunning = S.enabled ~= false and (S.mode == "spot" or S.mode == "kill") and S.spotRound ~= nil
      if S.uiScanRequested or S.scanJob or (#rows == 0 and S.enabled ~= false and not spotRunning) then
        rows, err = scanNear(60)
        S.uiRows = rows
        if not S.scanJob then S.uiScanRequested = false end
      end
    end
    local near = {}
    for i, row in ipairs(rows) do
      if i > 40 then break end
      near[#near + 1] = string.format(
        '{"name":%s,"uuid":%s,"entityId":%d,"petId":%d,"dist":%.1f,"dex":%s,"dexSrc":%s,"boss":%s,"catchable":%s,"hp":%.0f,"totalHp":%.0f,"visited":%s}',
        jsonString(row.name), jsonString(row.uuid), row.entity_id or 0, row.pet_id or 0, row.distance or 0,
        row.dex ~= nil and tostring(row.dex) or "null",
        jsonString(row.dex_source or ""),
        row.boss and "true" or "false",
        row.catchable and "true" or "false",
        row.hp or 0, row.total_hp or 0, (row.uuid and (S.visited["e" .. tostring(row.uuid)] or (S.tpDone or {})["e" .. tostring(row.uuid)] or (S.nearMark or {})["e" .. tostring(row.uuid)])) and "true" or "false")
    end
    local pointRows = {}
    if origin then
      -- 只取最近的 30 个：逐个插入一个有序小表，不对上千个点位整体排序
      local sorted, dists = {}, {}
      for _, point in ipairs(S.points or {}) do
        local d = distance(origin, point)
        local n = #sorted
        if n < 30 or d < dists[n] then
          local i = math.min(n, 29) + 1
          while i > 1 and dists[i - 1] > d do
            if i <= 30 then sorted[i], dists[i] = sorted[i - 1], dists[i - 1] end
            i = i - 1
          end
          sorted[i], dists[i] = point, d
        end
      end
      for index, point in ipairs(sorted) do
        if index > 30 then break end
        pointRows[#pointRows + 1] = string.format(
          '{"name":%s,"dist":%.1f,"visited":%s,"id":%d}',
          jsonString(point.name or ""), dists[index],
          S.visited[pointKey(point)] and "true" or "false",
          tonumber(point.object_id) or 0)
      end
    end
    local ballRows = {}
    for i, row in ipairs(ballInventory()) do
      if i > 10 then break end
      ballRows[#ballRows + 1] = string.format('{"id":%d,"count":%d,"name":%s}', row.id, row.count, jsonString(row.name or ""))
    end
    local targetJson = "null"
    if S.target then
      local kind = (S.target.uuid and not S.target.object_id) and "creature" or "point"
      targetJson = string.format('{"name":%s,"kind":%s,"dex":%s,"dexSrc":%s}',
        jsonString(S.target.name or ""), jsonString(kind),
        S.target.dex ~= nil and tostring(S.target.dex) or "null",
        jsonString(S.target.dex_source or ""))
    end
    local history = {}
    for i, item in ipairs(S.history or {}) do
      if i > 50 then break end
      if type(item) == "table" then
        history[#history + 1] = string.format(
          '{"t":%s,"name":%s,"before":%d,"after":%d,"ok":%s,"ball":%d,"ballName":%s,"special":%s}',
          jsonString(item.t or ""), jsonString(item.name or ""),
          tonumber(item.before) or 0, tonumber(item.after) or 0,
          item.ok and "true" or "false", tonumber(item.ball) or 0,
          jsonString(item.ballName or ""), jsonString(item.special or ""))
      else
        history[#history + 1] = jsonString(tostring(item))
      end
    end
    local wanted = {}
    for _, name in ipairs(S.wanted or {}) do wanted[#wanted + 1] = jsonString(name) end
    local logs = {}
    for _, line in ipairs(S.log or {}) do logs[#logs + 1] = jsonString(line) end
    local cap = captureState()
    -- 未在捕捉时也去读一次当前星结卡，介面才能确认“卡选没选”。
    local ball, ballSource = pickBall()
    local ballCount = 0
    if ball > 0 then
      local bag = world().BagMgr
      if bag then pcall(function() ballCount = tonumber(bag:getItemNumByItemId(ball)) or 0 end) end
    end
    return string.format(
      '{"ready":true,"phase":%s,"mode":%s,"ball":%d,"ballCount":%d,"ballSource":%s,"balls":[%s],"target":%s,"history":[%s],"stats":{"attempt":%d,"ok":%d,"fail":%d,"released":%d,"crafted":%d,"last":%s},"special":%s,"probe":%s,"capStage":%s,"capError":%s,"scanError":%s,"targets":[%s],"near":[%s],"killCount":%d,"tpCount":%d,"tpLog":[%s],"pointList":[%s],"log":[%s],"logSeq":%d}',
      jsonString(S.phase or "idle"), jsonString(S.mode or "near"),
      ball, ballCount, jsonString(ballSource or ""),
      table.concat(ballRows, ","), targetJson, table.concat(history, ","),
      tonumber(S.stats and S.stats.attempt) or 0, tonumber(S.stats and S.stats.ok) or 0,
      tonumber(S.stats and S.stats.fail) or 0, tonumber(S.stats and S.stats.released) or 0,
      tonumber(S.stats and S.stats.crafted) or 0, jsonString((S.stats and S.stats.last) or ""),
      jsonString((function()
        local parts = {}
        for kind, count in pairs(S.specialStats or {}) do parts[#parts + 1] = string.format("%s %d", kind, count) end
        table.sort(parts)
        return table.concat(parts, " · ")
      end)()),
      jsonString(S.probeText or ""),
      jsonString(cap.stage or "idle"), jsonString(cap.error or ""),
      jsonString(err or ""),
      table.concat(wanted, ","), table.concat(near, ","),
      tonumber(S.killCount) or 0,
      tonumber(S.tpCount) or 0, (function()
        local out = {}
        for i, line in ipairs(S.tpLog or {}) do
          if i > 20 then break end
          out[#out + 1] = jsonString(line)
        end
        return table.concat(out, ",")
      end)(),
      table.concat(pointRows, ","), table.concat(logs, ","), tonumber(S.logSeq) or 0)
  end)
  if okAll then return ret end
  return '{"ready":false,"error":' .. jsonString(tostring(ret)) .. '}'
end
S.snapshot = profWrap("S.snapshot", S.snapshot)

-- 一键探测：把图鉴/背包相关物件是否存在写进日志，便于排查“图鉴未知”
function S.probe()
  local okAll, ret = pcall(function()
    local out = {}
    local function add(key, value) out[#out + 1] = key .. "=" .. tostring(value) end

    -- 1) 关键全域性是否存在（rawget / 懒载入）
    for _, name in ipairs({"L_CatalogStore", "L_PetStore", "L_GameTpl", "L_Config", "L_WordsTpl", "L_DataUtil", "L_StoreManager", "L_Net", "L_BagStore"}) do
      local raw = G(name) and "y" or "n"
      local lazy = raw == "y" and "y" or (GG(name) and "y" or "n")
      add(name, raw .. "/" .. lazy)
    end

    -- 2) 最近一只奇波：把所有可能存次数的容器都 dump 出来
    local rows = scanNear(80)
    local row = rows and rows[1]
    if row then
      add("nearest", string.format("%s petId=%s dex=%s src=%s", tostring(row.name), tostring(row.pet_id), tostring(row.dex), tostring(row.dex_source)))
      local petId = tonumber(row.pet_id) or 0
      local store = GG("L_CatalogStore")
      local data
      if store then pcall(function() data = store.data end) end
      if data == nil and store then pcall(function() data = store:getData() end) end
      if data and petId > 0 then
        for _, field in ipairs({"petCatalog", "petAttr", "petCatalogMap", "waitGetRewardInfo", "cachedPetCatalogNew", "petElementAttr"}) do
          local box
          pcall(function() box = data[field] end)
          if box then
            local value
            pcall(function() value = box[petId] end)
            if value == nil then pcall(function() value = box[tostring(petId)] end) end
            add("cat." .. field, value ~= nil and dumpFields(value, 16) or "nil")
          end
        end
      end
      local petStore = GG("L_PetStore")
      if petStore and petStore.getPetCatalogInfo and petId > 0 then
        local info
        pcall(function() info = petStore:getPetCatalogInfo(petId) end)
        add("store.getPetCatalogInfo", dumpFields(info, 16))
      end
    else
      add("nearest", "none")
    end

    -- 3) 捕捉管理器：把所有和 Rate/Catch/Probab 有关的方法与栏位列出来
    local mgr = catchManager()
    if mgr then
      local methods = {}
      pcall(function()
        local list = mgr:GetType():GetMethods(60)
        for i = 0, list.Length - 1 do
          local name = tostring(list[i].Name)
          if name:find("Rate") or name:find("Catch") or name:find("Probab") then
            methods[#methods + 1] = name .. "/" .. tostring(list[i]:GetParameters().Length)
          end
        end
      end)
      add("mgr.methods", table.concat(methods, ","))
      local fields = {}
      pcall(function()
        local list = mgr:GetType():GetFields(60)
        for i = 0, list.Length - 1 do
          local name = tostring(list[i].Name)
          if name:find("Rate") or name:find("Catch") or name:find("Ball") then fields[#fields + 1] = name end
        end
      end)
      add("mgr.fields", table.concat(fields, ","))
    end

    -- 4) 模板：卡名（L_GameTpl 的方法挂在元表上，pairs 看不到）
    local game = GG("L_GameTpl")
    if game then
      local mt = getmetatable(game)
      if mt then
        local names = {}
        local index = (type(mt) == "table" and mt.__index) or mt
        pcall(function() for key in pairs(index) do if type(key) == "string" and #names < 24 then names[#names + 1] = key end end end)
        table.sort(names)
        add("tpl.meta", table.concat(names, ","))
      end
      for _, cardId in ipairs({}) do
        local attempts = {}
        pcall(function()
          if game.getItemTpl then
            local tpl = game:getItemTpl()
            if tpl and tpl.getTplById then
              local tplRow = tpl:getTplById(cardId)
              attempts[#attempts + 1] = "getTplById=" .. dumpFields(tplRow, 6)
              if tplRow and tpl.getName then attempts[#attempts + 1] = "name=" .. tostring(tpl:getName(tplRow)) end
            end
          end
        end)
        pcall(function() if game.getItemTplById then attempts[#attempts + 1] = "getItemTplById=" .. dumpFields(game:getItemTplById(cardId), 6) end end)
        pcall(function() if game.getItemName then attempts[#attempts + 1] = "getItemName=" .. tostring(game:getItemName(cardId)) end end)
        add("item" .. tostring(cardId), table.concat(attempts, " ; "))
      end
    end

    local login = {}
    pcall(function()
      for key in pairs(_G) do
        if type(key) == "string" and (key:find("Login") or key:find("Enter") or key:find("Start") or key:find("Loading")) and #login < 16 then
          login[#login + 1] = key
        end
      end
    end)
    table.sort(login)
    add("loginGlobals", table.concat(login, ","))
    local registry = GG("L_ManagerRegistry")
    if registry then
      local keys = {}
      pcall(function() for key in pairs(registry) do if #keys < 20 then keys[#keys + 1] = tostring(key) end end end)
      add("registry", table.concat(keys, ","))
    end

    for _, name in ipairs({"L_WordsTpl", "L_Config", "L_DataUtil", "L_Lang"}) do
      local obj = GG(name)
      if obj then
        local keys = {}
        pcall(function() for key in pairs(obj) do if #keys < 12 then keys[#keys + 1] = tostring(key) end end end)
        local mt = getmetatable(obj)
        if mt then
          local index = (type(mt) == "table" and mt.__index) or mt
          pcall(function() for key in pairs(index) do if #keys < 24 then keys[#keys + 1] = tostring(key) end end end)
        end
        add(name .. ".keys", table.concat(keys, ","))
      end
      local tries = {}
      local words = GG("L_WordsTpl")
      if words then
        for _, method in ipairs({"getWord", "GetWord", "getText", "GetText", "getName", "GetName"}) do
          local fn
          pcall(function() fn = words[method] end)
          if type(fn) == "function" then
            for _, key in ipairs({tostring(1000001), "item_1000001", "1000001_name"}) do
              local ok, value = pcall(function() return fn(words, key) end)
              if ok and value ~= nil then tries[#tries + 1] = method .. "(" .. key .. ")=" .. tostring(value) end
            end
          end
        end
      end
      if #tries > 0 then add(name .. ".try", table.concat(tries, " ; ")) end
    end

    do
      local pm = playerManager()
      add("PlayerManager", pm and "y" or "n")
      if pm then
        local hand, prob
        pcall(function() hand = pm.m_PetHandBookInfoDic end)
        pcall(function() prob = pm.m_serverCatchProbabilityDict end)
        local function sizeOf(dict)
          if not dict then return "nil" end
          local count = -1
          pcall(function() count = dict.Count or dict.count or -1 end)
          return tostring(count)
        end
        add("handbookDict", sizeOf(hand))
        add("probabilityDict", sizeOf(prob))
      end
    end

    do
      local toasts = {}
      pcall(function()
        for key in pairs(_G) do
          if type(key) == "string" and (key:find("Msg") or key:find("Tip") or key:find("Toast") or key:find("Fly")) and #toasts < 20 then
            toasts[#toasts + 1] = key
          end
        end
      end)
      table.sort(toasts)
      add("toastGlobals", table.concat(toasts, ","))
      add("toastWrapped", tostring(S.toastWrapped or 0))
    end

    local text = table.concat(out, " § ")
    S.probeText = text
    note(string.format("探测完成：%d 段（已写入“复制诊断资讯”）", #out))
    return "ok|" .. string.format("探测完成：%d 段，点“复制诊断资讯”取全文", #out)
  end)
  if okAll then return ret end
  return "ERR|" .. clean(ret)
end

-- 登入页自动进入：逐个尝试常见入口（找不到就返回 had=none，便于探测）
function S.tryEnter()
  local tried = {}
  local function attempt(label, fn)
    local ok, err = pcall(fn)
    tried[#tried + 1] = label .. "=" .. (ok and "ok" or clean(err))
    return ok
  end
  for _, name in ipairs({"L_LoginMgr", "L_LoginManager", "L_LoginStore", "L_PlayerManager", "L_LoadingMediator"}) do
    local obj = GG(name)
    if obj then
      for _, method in ipairs({"EnterGame", "enterGame", "StartGame", "startGame", "EnterWorld", "enterWorld", "OnClickEnter", "Login", "login", "Enter"}) do
        local fn
        pcall(function() fn = obj[method] end)
        if type(fn) == "function" then
          if attempt(name .. "." .. method, function() return fn(obj) end) then
            return "ok|" .. table.concat(tried, ",")
          end
        end
      end
    end
  end
  local cs = CS and CS.Lens and CS.Lens.Gameplay
  if cs then
    for _, path in ipairs({"Login", "Modules.Login", "Modules.Azur"}) do
      pcall(function()
        local mod = cs
        for part in tostring(path):gmatch("[^%.]+") do mod = mod and mod[part] end
        if mod then
          for _, method in ipairs({"EnterGame", "StartGame", "Login"}) do
            local fn = mod[method]
            if type(fn) == "function" then attempt("CS." .. path .. "." .. method, function() return fn() end) end
          end
        end
      end)
    end
  end
  return "ERR|" .. (#tried > 0 and table.concat(tried, ",") or "未找到登入入口")
end

-- 遮蔽捕捉失败时的提示弹窗（例如“战斗单位不存在”）
local TOAST_NAMES = {"L_FlyMsg", "L_FlyMsgMgr", "L_MessageMgr", "L_TipMgr", "L_TipsMgr",
                     "L_ToastMgr", "L_FlyWordMgr", "L_MsgBoxMgr", "L_NoticeMgr",
                     "L_MessageBoxMgr", "L_AlertMgr"}
local TOAST_METHODS = {"show", "Show", "showMsg", "ShowMsg", "tip", "Tip", "showTip", "ShowTip",
                       "addMsg", "AddMsg", "fly", "Fly", "showFlyMsg", "ShowFlyMsg",
                       "showMessage", "ShowMessage", "alert", "Alert", "popup", "Popup"}
local BLOCK_WORDS = {
  "战斗单位不存在", "单位不存在", "目标不存在",
  "不可星结", "无法星结", "不可捕捉", "星结失败",
  "不存在物品型别", "物品型别不存在", "物品不存在", "道具不足", "条件不足",
}

-- Azur: wrappers are recorded so S.restoreToasts() can put the game's functions back, and they
-- only act while capture is running (S.enabled). Kibo also replaced C# FlyMsgManager methods for
-- good; that part is left out because it cannot be undone.
function installToastFilter()
  if S.toastFiltered then return end
  S.toastOriginals = S.toastOriginals or {}
  local wrapped = 0
  for _, name in ipairs(TOAST_NAMES) do
    local obj = GGC(name)
    if obj then
      for _, method in ipairs(TOAST_METHODS) do
        local fn
        pcall(function() fn = obj[method] end)
        if type(fn) == "function" then
          local ok = pcall(function()
            obj[method] = function(self, text, ...)
              if S.enabled == true then
                if S.muteAllToasts then return end          -- 全遮蔽：任何提示都不弹
                local message = tostring(text or "")
                for _, word in ipairs(BLOCK_WORDS) do
                  if message:find(word, 1, true) then return end
                end
              end
              return fn(self, text, ...)
            end
          end)
          if ok then
            wrapped = wrapped + 1
            S.toastOriginals[#S.toastOriginals + 1] = {obj = obj, method = method, fn = fn}
          end
        end
      end
    end
  end
  S.toastFiltered = wrapped > 0
  S.toastWrapped = wrapped
  return wrapped
end
installToastFilter = profWrap("installToastFilter", installToastFilter)

function S.restoreToasts()
  for i = #(S.toastOriginals or {}), 1, -1 do
    local entry = S.toastOriginals[i]
    pcall(function() entry.obj[entry.method] = entry.fn end)
  end
  for _, entry in pairs(S.rewardOriginals or {}) do
    pcall(function() entry.obj[entry.method] = entry.fn end)
  end
  S.rewardOriginals = {}
  S.toastOriginals = {}
  S.toastFiltered = false
  S.toastRetryAt = nil
  S.toastWrapped = 0
  return "ok"
end

-- nil 保留上一份输入，空字串清空。未变化的文字不再解析分配。
function S.setInputs(targets, points, ballList)
  if targets ~= nil and (targets ~= S.targetsText or not S.wanted) then
    S.targetsText, S.wanted = targets, {}
    for item in tostring(targets):gmatch("[^\n]+") do
      local name = item:gsub("^%s+", ""):gsub("%s+$", "")
      if #name > 0 then S.wanted[#S.wanted + 1] = name end
    end
  end
  if points ~= nil and (points ~= S.pointsText or not S.points) then
    S.pointsText, S.points = points, parsePoints(points)
  end
  if ballList ~= nil and (ballList ~= S.ballListText or not S.allowBalls) then
    S.ballCache, S.cardProbe = nil, nil
    S.ballListText, S.allowBalls = ballList, {}
    local anyAllowed = false
    for token in tostring(ballList):gmatch("[^,%s]+") do
      local id = tonumber(token)
      if id and id > 0 then S.allowBalls[id] = true; anyAllowed = true end
    end
    S.allowAllBalls = not anyAllowed
  end
  return "ok"
end

-- 未在捕捉时也允许 C++ 推送上下文（卡兜底 / 手动卡 / 世界 ID / 允许列表）
-- 介面“刷新附近奇波”按钮：清快取，下次快照重扫
function S.refreshUi()
  S.uiRows = nil
  S.scanJob = nil
  S.scanCache = {}
  S.snapCache = {}
  S.uiScanRequested = true
  return "ok"
end

function S.setContext(ballFallback, ballOverride, world, ballList, enabled)
  S.enabled = flag(enabled)
  S.ballFallback = tonumber(ballFallback) or 0
  local nextBallOverride = tonumber(ballOverride) or 0
  if nextBallOverride ~= S.ballOverride then S.ballCache, S.cardProbe = nil, nil end
  S.ballOverride = nextBallOverride
  local worldNow = tonumber(world) or 0
  if worldNow > 0 and S.world ~= worldNow then
    S.visited, S.flagsCache, S.dexCache, S.scanCache, S.snapCache = {}, {}, {}, {}, {}
    S.scanJob, S.target, S.phase, S.arrived_at = nil, nil, "idle", nil
    S.world = worldNow
  end
  S.setInputs(nil, nil, ballList)
  return "ok"
end


-- 放生介面诊断 v7：快速选择/确认页的绑定、回拨、选项结构（只读）
function S.probeUI()
  local lines = {}
  local function add(text) lines[#lines + 1] = tostring(text) end
  add("Kibo UI probe: " .. tostring(now()))
  local ui = GG("L_UI")
  add("L_UI=" .. (ui and "yes" or "no"))
  local function dumpMethods(label, page)
    if type(page) ~= "table" then return end
    local methods = page.methods
    if type(methods) ~= "table" then add(label .. " no methods"); return end
    local fns = {}
    for key, fn in pairs(methods) do if type(fn) == "function" then fns[#fns + 1] = tostring(key) end end
    table.sort(fns)
    add(label .. " methods: " .. table.concat(fns, ","))
    local mods = page.modules
    if type(mods) == "table" then
      for key, mod in pairs(mods) do
        local mf = {}
        if type(mod) == "table" then
          for name, fn in pairs(mod) do if type(fn) == "function" then mf[#mf + 1] = tostring(name) end end
        end
        table.sort(mf)
        if #mf > 0 then add(label .. " module " .. tostring(key) .. ": " .. table.concat(mf, ",")) end
      end
    end
  end
  if ui then
    local ok, pages = pcall(function() return ui:getAllPages() end)
    add("getAllPages=" .. tostring(ok) .. " type=" .. type(pages))
    if ok and type(pages) == "table" then
      for key, page in pairs(pages) do
        local name = type(key) == "string" and key or (type(page) == "table" and page.name) or nil
        add("PAGE " .. tostring(name))
        dumpMethods("  " .. tostring(name), page)
      end
    end
    local candidates = {"pageProduct","pageProductMain","pageCraft","pageCraftMain","pageMake","pageManufacture",
      "pageWorkbench","pageProductPet","pagePetProduct","pagePetBox","pagePetReleaseQuickSelect","pagePetReleaseConfirm",
      "pagePet","pagePetHouse","pagePetCraft","pageCraftPet"}
    for _, name in ipairs(candidates) do
      local open = false
      if ui.checkPageOpen then pcall(function() open = ui:checkPageOpen(name) == true end) end
      if open then
        add("OPEN " .. name)
        local page = nil
        pcall(function() page = ui:getPage(name) end)
        dumpMethods("  " .. name, page)
      end
    end
  end
  local okLoaded, loaded = pcall(function() return package.loaded end)
  if okLoaded and type(loaded) == "table" then
    for name, mod in pairs(loaded) do
      if type(name) == "string" then
        local lower = name:lower()
        if lower:find("product") or lower:find("craft") or lower:find("make") then
          add("MODULE " .. name)
          if type(mod) == "table" then
            local fns = {}
            for key, fn in pairs(mod) do if type(fn) == "function" then fns[#fns + 1] = tostring(key) end end
            table.sort(fns)
            add("  funcs: " .. table.concat(fns, ","))
          end
        end
      end
    end
  end
  local function signature(label, fn)
    if type(fn) ~= "function" then add(label .. " not function"); return end
    local ok, info = pcall(debug.getinfo, fn, "uS")
    if ok and info then add(label .. " params=" .. tostring(info.nparams) .. " ups=" .. tostring(info.nups)) end
  end
  local function dumpClassFields(label, cls)
    if type(cls) ~= "table" then add(label .. " type=" .. type(cls)); return end
    local fields = {}
    for key, value in pairs(cls) do
      if type(value) ~= "function" then fields[#fields + 1] = tostring(key) .. ":" .. type(value) end
    end
    table.sort(fields)
    add(label .. " fields: " .. table.concat(fields, ","))
    for _, getter in ipairs({"getInstance","instance","_instance","inst","singleton"}) do
      local value = cls[getter]
      if type(value) == "function" then
        local ok, inst = pcall(function() return value(cls) end)
        add(label .. ":" .. getter .. "() ok=" .. tostring(ok) .. " type=" .. type(inst))
        if ok and type(inst) == "table" then
          local fns = {}
          for key, fn in pairs(inst) do if type(fn) == "function" then fns[#fns + 1] = tostring(key) end end
          table.sort(fns)
          add(label .. " instance funcs: " .. table.concat(fns, ","))
        end
      elseif value ~= nil then
        add(label .. "." .. getter .. " type=" .. type(value))
      end
    end
  end
  local pm = nil
  pcall(function() pm = require("ui.manager.product.productManager") end)
  if not pm then pcall(function() pm = GG("ui.manager.product.productManager") end) end
  add("productManager=" .. type(pm))
  dumpClassFields("pm", pm)
  local store = nil
  pcall(function() store = require("ui.store.product.productStore") end)
  if not store then pcall(function() store = GG("ui.store.product.productStore") end) end
  add("productStore=" .. type(store))
  dumpClassFields("store", store)
  if type(store) == "table" then
    for _, name in ipairs({"req_CSProtoSimpleProductStart","req_CSProtoProductStartImmediately","getHadProductRecordNumById","getFastProductMap"}) do
      local fn = store[name]
      if type(fn) == "function" then
        local ok, info = pcall(debug.getinfo, fn, "uS")
        if ok and info then add("store." .. name .. " params=" .. tostring(info.nparams)) end
      end
    end
  end
  if type(pm) == "table" then
    for _, name in ipairs({"req_CSProtoSimpleProductStart","req_CSProtoProductStartImmediately","getMaxCanProductNum",
        "getQuickProductDataList","getProductDataListForPageProduct","getProductState","isMaterialEnough",
        "getCanDoMaxNum","req_CSProtoSimpleProductCancel"}) do signature("pm." .. name, pm[name]) end
    local ok, list = pcall(function() return pm:getQuickProductDataList() end)
    add("quickList ok=" .. tostring(ok) .. " type=" .. type(list))
    if ok and type(list) == "table" then
      local count, first = 0, nil
      for _, entry in pairs(list) do count = count + 1; if not first then first = entry end end
      add("quickList count=" .. count)
      if type(first) == "table" then
        local keys = {}
        for key in pairs(first) do keys[#keys + 1] = tostring(key) end
        table.sort(keys)
        add("quick sample keys: " .. table.concat(keys, ","))
      end
    end
  end
  local tpl = nil
  pcall(function() tpl = require("ui.configTpl.productsTpl") end)
  if not tpl then pcall(function() tpl = GG("ui.configTpl.productsTpl") end) end
  add("productsTpl=" .. type(tpl))
  if type(tpl) == "table" then
    local ok, list = pcall(function() return tpl:getList() end)
    add("productList ok=" .. tostring(ok) .. " type=" .. type(list) .. " err=" .. tostring(ok and "" or list))
    if ok and type(list) == "table" then
      local count, samples = 0, {}
      for _, row in pairs(list) do
        count = count + 1
        if #samples < 5 and type(row) == "table" then
          local name = ""
          pcall(function() name = tpl:getName(tpl:getId(row)) or "" end)
          samples[#samples + 1] = tostring(tpl:getId(row)) .. ":" .. tostring(name)
        end
      end
      add("productList count=" .. count .. " samples=" .. table.concat(samples, ";"))
    end
  end
  local function looksLikeStore(value)
    if type(value) ~= "table" then return false end
    local a = value["req_CSProtoSimpleProductStart"]
    local b = value["getQuickProductDataList"]
    local c = value["req_CSProtoProductStartImmediately"]
    return type(a) == "function" or type(b) == "function" or type(c) == "function"
  end
  local function dumpStore(label, value)
    local fns = {}
    for key, fn in pairs(value) do
      if type(fn) == "function" then fns[#fns + 1] = tostring(key) end
    end
    table.sort(fns)
    add(label .. " funcs: " .. table.concat(fns, ","))
    local fields = {}
    for key, field in pairs(value) do
      if type(field) ~= "function" then fields[#fields + 1] = tostring(key) .. ":" .. type(field) end
    end
    table.sort(fields)
    add(label .. " fields: " .. table.concat(fields, ","))
  end
  for _, name in ipairs({"L_ProductStore","L_ProductManager","L_Product","L_ProductAction","L_HomeProductStore","L_ProductState"}) do
    local value = GG(name)
    add("GG " .. name .. "=" .. type(value))
    if looksLikeStore(value) then dumpStore("  " .. name, value) end
  end
  local found = 0
  for key, value in pairs(_G) do
    if found < 8 and looksLikeStore(value) then
      found = found + 1
      add("GLOBAL STORE " .. tostring(key))
      dumpStore("  " .. tostring(key), value)
    end
  end
  local okLoaded2, loaded2 = pcall(function() return package.loaded end)
  if okLoaded2 and type(loaded2) == "table" then
    for key, value in pairs(loaded2) do
      if found < 16 and looksLikeStore(value) then
        found = found + 1
        add("LOADED STORE " .. tostring(key))
        dumpStore("  " .. tostring(key), value)
      end
    end
  end
  add("done")
  return table.concat(lines, "\n")
end

function S.probeRelease()
  local lines = {}
  local function add(text) lines[#lines + 1] = tostring(text) end
  add("Kibo release UI probe v7")
  add("clock=" .. tostring(now()))
  local function signature(label, fn)
    if type(fn) ~= "function" then add(label .. " not function"); return end
    local ok, info = pcall(debug.getinfo, fn, "uS")
    if not ok or type(info) ~= "table" then add(label .. " info err"); return end
    local ups = {}
    for i = 1, 10 do
      local name = debug.getupvalue(fn, i)
      if not name then break end
      ups[#ups + 1] = tostring(name)
    end
    add(label .. " params=" .. tostring(info.nparams) .. " ups=" .. table.concat(ups, ","))
  end
  local function dumpTable(label, obj, depth, numeric)
    if type(obj) ~= "table" then add(label .. " type=" .. type(obj)); return end
    local fields, items = {}, {}
    for key, value in pairs(obj) do
      if type(key) == "number" then
        items[#items + 1] = tostring(key) .. ":" .. type(value)
      elseif type(key) == "string" then
        if type(value) == "function" then
          fields[#fields + 1] = key .. ":fn"
        elseif type(value) == "table" then
          fields[#fields + 1] = key .. ":table"
        else
          fields[#fields + 1] = key .. "=" .. tostring(value)
        end
      end
    end
    table.sort(fields); table.sort(items)
    add(label .. " fields: " .. table.concat(fields, ","))
    if #items > 0 then add(label .. " numeric(" .. #items .. "): " .. table.concat(items, ",")) end
    if depth > 0 then
      for key, value in pairs(obj) do
        if type(key) == "string" and type(value) == "table" and key ~= "class" and key ~= "cls" and key ~= "parent" and key ~= "modules" and key ~= "bindComponentsCache" and key ~= "uiBinding" and key ~= "csharpPage" and key ~= "config" then
          dumpTable(label .. "." .. key, value, depth - 1, false)
        end
      end
    end
  end
  local ui = GG("L_UI")
  local function pageOf(name)
    local page = nil
    if ui and ui.getPage then pcall(function() page = ui:getPage(name) end) end
    return page
  end
  local quick = nil
  if ui and ui.checkPageOpen and ui:checkPageOpen("pagePetReleaseQuickSelect") then quick = pageOf("pagePetReleaseQuickSelect") end
  if quick then
    add("QUICK SELECT")
    local options = quick.options
    if type(options) == "table" then
      dumpTable("quick.options", options, 1, false)
      if type(options.callback) == "function" then signature("quick.options.callback", options.callback) end
    end
    if type(quick.bind) == "table" then dumpTable("quick.bind", quick.bind, 1, false) end
    local methods = quick.methods
    if type(methods) == "table" then
      for key, fn in pairs(methods) do signature("quick.methods." .. tostring(key), fn) end
    end
    local mods = quick.modules
    if type(mods) == "table" then
      for key, mod in pairs(mods) do dumpTable("quick.modules." .. tostring(key), mod, 2, true) end
    end
  end
  local confirm = nil
  if ui and ui.checkPageOpen and ui:checkPageOpen("pagePetReleaseConfirm") then confirm = pageOf("pagePetReleaseConfirm") end
  if confirm then
    add("CONFIRM")
    local options = confirm.options
    if type(options) == "table" then
      dumpTable("confirm.options", options, 1, false)
      if type(options.pets) == "table" then
        local count, first = 0, nil
        for _, pet in pairs(options.pets) do count = count + 1; if not first then first = pet end end
        add("confirm.options.pets count=" .. count)
        if type(first) == "table" then dumpTable("confirm.pet sample", first, 1, false) end
      end
    end
    if type(confirm.bind) == "table" then dumpTable("confirm.bind", confirm.bind, 1, false) end
    local methods = confirm.methods
    if type(methods) == "table" then
      for key, fn in pairs(methods) do signature("confirm.methods." .. tostring(key), fn) end
    end
    local mods = confirm.modules
    if type(mods) == "table" then
      for key, mod in pairs(mods) do
        dumpTable("confirm.modules." .. tostring(key), mod, 1, true)
        if type(mod) == "table" and type(mod.methods) == "table" then
          for name, fn in pairs(mod.methods) do signature("confirm.modules." .. tostring(key) .. ".methods." .. tostring(name), fn) end
        end
      end
    end
    if type(confirm.rewards) == "table" then dumpTable("confirm.rewards", confirm.rewards, 0, false) end
  end
  local managerClass = nil
  pcall(function() managerClass = require("ui.manager.pet.petReleaseManager") end)
  if managerClass then
    dumpTable("managerClass", managerClass, 0, false)
    if type(managerClass.instance) == "table" then
      dumpTable("managerClass.instance", managerClass.instance, 1, false)
    end
  end
  local found = 0
  pcall(function()
    for key, value in pairs(_G) do
      if found < 10 and type(key) == "string" and type(value) == "table" then
        local hasManager = false
        pcall(function() hasManager = type(value.selectGuids) == "table" and type(value.setPetSelectedRelease) == "function" end)
        if hasManager then
          add("GLOBAL LIVE MANAGER " .. key)
          dumpTable("  " .. key, value, 1, false)
          found = found + 1
        end
      end
    end
  end)
  if found == 0 then add("no global live manager") end
  add("done")
  return table.concat(lines, "\n")
end

function S.openPetBox()
  local ui = GG("L_UI")
  if not ui then return "no-ui" end
  local ok, err = pcall(function() return ui:open("pagePetBox") end)
  if ok then return "ok" end
  local ok2, err2 = pcall(function() return ui:createPage("pagePetBox") end)
  if ok2 then return "created" end
  return "fail:" .. tostring(err) .. "/" .. tostring(err2)
end

function S.onEnabled()
  S.enableCheck = true
  return "ok"
end

function S.taskFinished()
  S.releasePending = false
  S.cycleDelayUntil = now() + 2.5
  return "ok"
end

function S.releaseFinished()
  S.releasePending = false
  S.releaseCooldownUntil = now() + 600
  return "ok"
end

function S.setTargets(text)
  local list = {}
  for item in tostring(text or ""):gmatch("[^\n]+") do
    item = item:gsub("^%s+", ""):gsub("%s+$", "")
    if #item > 0 then list[#list + 1] = item end
  end
  S.wanted = list
  return "ok"
end

function S.setResumeTimer(value)
  S.resumeTimer = (value == nil) or flag(value)
  return "ok"
end

function S.stop()
  S.enabled = false
  S.runOkBase = nil   -- 下次开始运行时重新计算单次捕捉数量
  S.runPetBase = nil  -- 下次开始运行时重新记录仓库里已有的奇波（只放生之后新捕捉到的）
  applyDamageText()
  -- resumeTimer=true：保留本轮计时和进度，重开后继续倒计时；
  -- resumeTimer=false：清空计时和进度，重开后从第一点开始新一轮。
  if not S.resumeTimer then
    S.spotRound = nil
    S.listT0 = 0
    S.listWaitReached = false
    S.listWaitPending = false
    S.verify = nil
    S.visited = {}
    S.tpDone = {}
    S.nearMark = {}
    S.retry = nil
    S.phase = "idle"
    S.target = nil
    S.emptyPoints = 0
  end
  local cap = captureState()
  cap.stage = "idle"
  cap.error = nil
  phaseReset()
  S.scanJob = nil
  S.killing, S.retry = nil, nil
  S.ballCache = nil
  S.cooldown = {}
  return "ok"
end

-- 名单模式：待机结束后由 C++ 呼叫，清掉本轮进度重新开始
function S.resumeSweep()
  S.spotRound = nil
  S.visited = {}
  S.tpDone = {}
  S.nearMark = {}
  S.retry = nil
  S.verify = nil
  S.target = nil
  S.phase = "idle"
  S.listT0 = 0
  S.listWaitReached = false
  S.listWaitPending = false
  S.emptyPoints = 0
  note("刷新等待结束，开始下一轮名单捕捉")
  return "ok"
end
function S.reset()
  S.scanJob, S.scanCache, S.snapCache = nil, {}, {}
  S.killing, S.retry = nil, nil
  S.ballCache, S.cardProbe = nil, nil
  phaseReset()
  S.visited = {}
  S.history = {}
  S.log = {}
  S.cooldown = {}
  S.cap = {stage = "idle"}
  return "ok"
end

return "ok"
