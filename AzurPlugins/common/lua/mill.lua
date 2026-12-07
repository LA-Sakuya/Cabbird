-- 石磨（製粉所）自动加工：作物 -> 粉末/泥/酱（多品质配方，不含盐等矿石粉末）
-- 配方来自游戏自己的生产列表（ProductModule:GetProductDataListForPageProduct，IsFood = 多品质配方），
-- 原料组 TDProductsMultiQuality.calculateNeedMaterial（组#每份数量）-> TDFoodMaterialGroup.includeItems（作物 -> 品质），
-- 同品质的作物做出同品质的产物。下单 ReqCook(建筑, 配方, 份数, {作物}, {每份数量})，领取 ReqProductFinish。
local function G(k) return rawget(_G, k) end
local S = G("__azur_mill")
if type(S) ~= "table" or S.ver ~= 1 then
  S = {ver = 1}
  rawset(_G, "__azur_mill", S)
end
S.failed = S.failed or {}

local MILL_GROUP = 14              -- home_building_production.groupId of 製粉所
local KNOWN_MILLS = {[20141] = true}
local TYPE_LOW, TYPE_HIGH = 300, 360
local LIMIT_FALLBACK = 100         -- products.numberLimit

local function now()
  local ok, v = pcall(function() return tonumber(CS.UnityEngine.Time.realtimeSinceStartup) end)
  return (ok and v) or 0
end

local function clean(v)
  return (tostring(v or ""):gsub("[|\r\n]", " "))
end

local function homeStore()
  return CS.Lens.Gameplay.UI.Home.HomeStore.GetStore()
end

local function bagMgr()
  return CS.Lens.Gameplay.Modules.Azur.AzurWorld.BagMgr
end

local function have(id)
  local ok, v = pcall(function() return bagMgr():getItemNumByItemId(id) end)
  return (ok and tonumber(v)) or 0
end

local function tableRow(tableName, id)
  local ok, row = pcall(function() return CS.Azur.Gameplay.Table[tableName].GetData(id, false) end)
  if ok then return row end
end

local function itemName(id)
  local row = tableRow("TDCommonItemTable", id)
  if not row then return "" end
  local ok, v = pcall(function() return row.name.value end)
  return (ok and v and clean(v)) or ""
end

local function isMill(buildId)
  if KNOWN_MILLS[buildId] then return true end
  local row = tableRow("TDHomeBuildingProductionTable", buildId)
  local ok, group = pcall(function() return row.groupId end)
  return ok and group == MILL_GROUP
end

local function mills()
  local list = {}
  local builds = homeStore():GetBuildDatas()
  for guid, b in pairs(builds) do
    local ok, id = pcall(function() return b.buildId end)
    if ok and id and isMill(id) then list[#list + 1] = {guid = guid, build = b, id = id} end
  end
  table.sort(list, function(a, b) return a.guid < b.guid end)
  return list
end

local function rewardItem(productId)
  local row = tableRow("TDProductsTable", productId)
  local ok, reward = pcall(function() return row.rewardId end)
  if not ok or not reward then return 0 end
  local item = string.match(tostring(reward), "^%d+#(%d+)#")
  return tonumber(item) or 0
end

-- 重新读取配方。S.recipes：配方列表；S.byCrop：作物 -> 配方条目。
local function loadRecipes()
  local list, byCrop = {}, {}
  local m = mills()[1]
  if not m then return list, byCrop end
  local pm = homeStore().ProductModule
  local configs = pm:GetProductDataListForPageProduct(m.id, -1)
  for i = 0, configs.Count - 1 do
    local cfg = configs[i]
    if cfg.IsFood then
      local mq = cfg.Id
      local row = tableRow("TDProductsMultiQualityTable", mq)
      local okNeed, need = pcall(function() return row.calculateNeedMaterial end)
      local okExtra, extra = pcall(function() return row.uncalculateNeedMaterial end)
      local okOut, outs = pcall(function() return row.productId end)
      local simple = okNeed and need and need.Count == 1 and okOut and outs
                     and not (okExtra and extra and extra.Count > 0)
      if simple then
        local group, per = need[0][0], need[0][1]
        local pidByQuality = {}
        for j = 0, outs.Count - 1 do pidByQuality[outs[j][0]] = outs[j][1] end
        local groupRow = tableRow("TDFoodMaterialGroupTable", group)
        local okItems, items = pcall(function() return groupRow.includeItems end)
        local recipe = {mq = mq, per = per, lock = cfg.IsLock and true or false,
                        item = cfg.DefaultCommonItemId, crops = {}}
        if okItems and items then
          for crop, quality in pairs(items) do
            local pid = pidByQuality[quality]
            if pid then
              local entry = {crop = crop, quality = quality, pid = pid, out = rewardItem(pid), recipe = recipe}
              recipe.crops[#recipe.crops + 1] = entry
              byCrop[crop] = entry
            end
          end
        end
        table.sort(recipe.crops, function(a, b) return a.quality < b.quality end)
        if #recipe.crops > 0 then list[#list + 1] = recipe end
      end
    end
  end
  return list, byCrop
end

-- R|配方|锁定|每份数量|产物|产物名
-- C|配方|品质|作物|库存|产物|作物名|产物名
function S.recipes()
  local ok, list, byCrop = pcall(loadRecipes)
  if not ok then return "ERR|" .. clean(list) end
  S.list, S.byCrop = list, byCrop
  local out = {}
  for _, r in ipairs(list) do
    out[#out + 1] = string.format("R|%d|%d|%d|%d|%s", r.mq, r.lock and 1 or 0, r.per, r.item or 0, itemName(r.item or 0))
    for _, c in ipairs(r.crops) do
      out[#out + 1] = string.format("C|%d|%d|%d|%d|%d|%s|%s", r.mq, c.quality, c.crop, have(c.crop), c.out,
                                    itemName(c.crop), itemName(c.out))
    end
  end
  return table.concat(out, "\n")
end

-- 背包里的家园物品：id|数量|类型|名称
function S.items()
  local out = {}
  local ok, err = pcall(function()
    for id, it in pairs(bagMgr().itemDic) do
      local row = tableRow("TDCommonItemTable", id)
      local okType, kind = pcall(function() return row.type end)
      local num = tonumber(it.itemNum) or 0
      if okType and kind and kind >= TYPE_LOW and kind <= TYPE_HIGH and num > 0 then
        out[#out + 1] = string.format("%d|%d|%d|%s", id, num, kind, itemName(id))
      end
    end
  end)
  if not ok then return "ERR|" .. clean(err) end
  return table.concat(out, "\n")
end

-- M|建筑|已用队列|队列上限|可领取|队列中剩余份数|已完成未领取份数
function S.status()
  local out = {}
  local ok, err = pcall(function()
    local pm = homeStore().ProductModule
    for _, m in ipairs(mills()) do
      local products = m.build.products
      local left, done = 0, 0
      for i = 0, products.Count - 1 do
        local p = products[i]
        left = left + (tonumber(p.totalCount) or 0)
        done = done + (tonumber(p.finishCount) or 0)
      end
      out[#out + 1] = string.format("M|%d|%d|%d|%d|%d|%d", m.guid, products.Count, pm:GetMaxproduceQueueNum(m.id),
                                    m.build:CanReward() and 1 or 0, left, done)
    end
  end)
  if not ok then return "ERR|" .. clean(err) end
  return table.concat(out, "\n")
end

function S.reset()
  S.failed, S.pending = {}, nil
  return "ok"
end

local function serverNow()
  local ok, v = pcall(function() return tonumber(CS.Azur.Gameplay.Core.Misc.TimeUtility.NowServer) end)
  return (ok and v) or os.time()
end

-- 一台石磨的队列：剩余份数、已完成未领取份数、估计全部做完还要几秒。
-- 只有正在做的那一单带时间（startTime = 这一份开始，finishTime = 这一份完成，totalFinishTime = 这一单完成），
-- 排在后面的单按这一份的用时估算
local function progress(m)
  local products = m.build.products
  local left, done, finish, unit, waiting = 0, 0, 0, 0, 0
  for i = 0, products.Count - 1 do
    local p = products[i]
    local tot = tonumber(p.totalCount) or 0
    left = left + tot
    done = done + (tonumber(p.finishCount) or 0)
    local t = tonumber(p.totalFinishTime) or 0
    if tot > 0 and t > 0 then
      finish = math.max(finish, t)
      unit = math.max(unit, (tonumber(p.finishTime) or 0) - (tonumber(p.startTime) or 0))
    elseif tot > 0 then
      waiting = waiting + tot
    end
  end
  local secs = finish > 0 and math.max(0, finish - serverNow()) + waiting * math.max(unit, 0) or 0
  return left, done, secs
end

-- 整台石磨的单全部做完才一次领取，做到一半不领
local function collectAll(list)
  local pm, n = homeStore().ProductModule, 0
  for _, m in ipairs(list) do
    local left, done = progress(m)
    if left == 0 and done > 0 and m.build:CanReward() then
      local ok = pcall(function() pm:ReqProductFinish(m.guid, nil) end)
      if ok then n = n + 1 end
    end
  end
  return n
end

-- 没有可下的单时，到最早一台石磨全部做完还要几秒（0 = 没有在做的）
local function nextFinish(list)
  local best = 0
  for _, m in ipairs(list) do
    local left, _, secs = progress(m)
    if left > 0 and (best == 0 or secs < best) then best = math.max(secs, 1) end
  end
  return math.ceil(best)
end

local function uintArray(value)
  local a = CS.System.Array.CreateInstance(typeof(CS.System.UInt32), 1)
  a[0] = value
  return a
end

-- jobs："作物:份数,作物:份数"（份数 -1 = 库存能做多少做多少），按顺序处理。
-- 返回 状态|领取次数|确认作物|确认份数|失败作物|下单作物|下单份数|可休眠秒数（full/idle 时到当前这单做完）
-- 状态：sent 已下单；wait 等待上一单确认；full 队列已满；idle 没有可做的；nomill 没有石磨
function S.tick(jobs, reserve, collect, wait)
  if not S.byCrop then
    local ok, list, byCrop = pcall(loadRecipes)
    if not ok then return "ERR|" .. clean(list) end
    S.list, S.byCrop = list, byCrop
  end
  local list = mills()
  if #list == 0 then return "nomill|0|0|0|0|0|0|0" end
  local collected = collect and collectAll(list) or 0
  local okCrop, okUnits, failed = 0, 0, 0
  local p = S.pending
  if p then
    -- 扣了作物或者队列多了一条都算服务器已接单（收获可能同时让作物变多）
    local queued = -1
    for _, m in ipairs(list) do
      if m.guid == p.guid then queued = m.build.products.Count end
    end
    if have(p.crop) < p.before or queued > p.queued then
      okCrop, okUnits, S.pending = p.crop, p.units, nil
    elseif now() - p.t < wait then
      return string.format("wait|%d|0|0|0|0|0|0", collected)
    else
      failed, S.failed[p.crop], S.pending = p.crop, true, nil
    end
  end
  local pm = homeStore().ProductModule
  local target
  for _, m in ipairs(list) do
    if m.build.products.Count < pm:GetMaxproduceQueueNum(m.id) then
      target = m
      break
    end
  end
  if not target then
    return string.format("full|%d|%d|%d|%d|0|0|%d", collected, okCrop, okUnits, failed, nextFinish(list))
  end
  reserve = math.max(0, tonumber(reserve) or 0)
  for crop, units in string.gmatch(jobs or "", "(%d+):(%-?%d+)") do
    crop, units = tonumber(crop), tonumber(units)
    local entry = S.byCrop[crop]
    if entry and not entry.recipe.lock and not S.failed[crop] and units ~= 0 then
      local stock = have(crop)
      local can = math.floor((stock - reserve) / entry.recipe.per)
      local okLimit, limit = pcall(function() return pm:GetMaxCanProductNum(entry.pid) end)
      limit = (okLimit and tonumber(limit) and limit > 0) and limit or LIMIT_FALLBACK
      local n = math.min(can, limit)
      if units > 0 then n = math.min(n, units) end
      if n > 0 then
        local ok, err = pcall(function()
          pm:ReqCook(target.guid, entry.recipe.mq, n, uintArray(crop), uintArray(entry.recipe.per), nil)
        end)
        if not ok then return "ERR|" .. clean(err) end
        S.pending = {crop = crop, units = n, before = stock, t = now(), guid = target.guid,
                     queued = target.build.products.Count}
        return string.format("sent|%d|%d|%d|%d|%d|%d|0", collected, okCrop, okUnits, failed, crop, n)
      end
    end
  end
  return string.format("idle|%d|%d|%d|%d|0|0|%d", collected, okCrop, okUnits, failed, nextFinish(list))
end
