
local function G(k) return rawget(_G, k) end
local S = G("__azur_pick")
if type(S) ~= "table" or S.ver ~= 3 then
  S = {ver = 3}
  rawset(_G, "__azur_pick", S)
end
S.tried = S.tried or {}
S.pending = S.pending or {}
S.meta = S.meta or {}

local CELL = 12.0
local CACHE_TTL = 45.0

local function setTipFilter(enabled)
  if not enabled then
    local set = S.errorSet
    if set then
      for code in pairs(S.ownedErrs or {}) do
        set:Remove(code)
        S.ownedErrs[code] = nil
      end
    end
    S.errorSet = nil
    return
  end
  local nd = CS.Azur and CS.Azur.Gameplay and CS.Azur.Gameplay.Core
             and CS.Azur.Gameplay.Core.Net and CS.Azur.Gameplay.Core.Net.NetDefine
  local set = nd and nd.NetErrCodeIgnoreSet
  if S.errorSet == set then return end
  if S.errorSet then setTipFilter(false) end
  if not set then return end
  S.errorSet, S.ownedErrs = set, {}
  for code = 21601, 21620 do
    if not set:Contains(code) and set:Add(code) then S.ownedErrs[code] = true end
  end
end

local function now()
  local ok, v = pcall(function() return tonumber(CS.UnityEngine.Time.realtimeSinceStartup) end)
  return (ok and v) or 0
end

local function finite(v)
  return type(v) == "number" and v == v and math.abs(v) < 1e8
end

local function isTrue(v)
  return v == true or v == 1
end

-- 列举解析（xLua 强型别匹配）
local function getObjEnum(name, num)
  local E = CS.Lens and CS.Lens.Gameplay and CS.Lens.Gameplay.Modules
            and CS.Lens.Gameplay.Modules.Azur
            and CS.Lens.Gameplay.Modules.Azur.EWorldObjectType
  if not E then return num end
  if name and E[name] ~= nil then return E[name] end
  if E.__CastFrom then
    local ok, v = pcall(E.__CastFrom, num)
    if ok and v ~= nil then return v end
  end
  return num
end

local function getInteractEnum(kind)
  local E = CS.Protocal and CS.Protocal.Cs and CS.Protocal.Cs.WorldObjInteractType
  if not E then return kind or 0 end
  if kind == 1 then return E.InteractCollectTool or 1 end
  if kind == 2 then return E.InteractAttacked or 2 end
  return E.InteractNormal or 0
end

local function mainControl(player)
  local ok, h = pcall(function() return player:GetPlayerMainControl(true) end)
  if ok and h then
    local okV, v = pcall(function() return h:IsValid() end)
    if okV and v then return h end
  end
  local ok2, h2 = pcall(function() return player:GetPlayerMainControl(false) end)
  if ok2 and h2 then
    local okV2, v2 = pcall(function() return h2:IsValid() end)
    if okV2 and v2 then return h2 end
  end
  return nil
end

local function ctx()
  local ok, w, map, city, hero, pos = pcall(function()
    local W = G("AzurWorld")
      or (CS.Lens and CS.Lens.Gameplay and CS.Lens.Gameplay.Modules
          and CS.Lens.Gameplay.Modules.Azur and CS.Lens.Gameplay.Modules.Azur.AzurWorld)
    if not W or not W.Instance then return nil end
    local c = tonumber(W.Instance.CurWorldId)
    if not c or c <= 0 then return nil end
    local m = W.service and W.service.map
    if not m or m.IsScenePrepared ~= true then return nil end
    local player = W.playerMgr and W.playerMgr.myPlayerData
    if not player then return nil end
    local h = mainControl(player)
    if not h or not h.entity or not h.entity.data then return nil end
    local p = h.entity.data:GetPosition()
    if not p then return nil end
    return W, m, c, h, p
  end)
  if not ok then return nil end
  return w, map, city, hero, pos
end

local function isActive(map, id)
  local ok, v = pcall(function() return map:IsObjectActive(id) == true end)
  return ok and v
end

local function isDone(map, id)
  local ok, d = pcall(function() return map:GetServerData(id) end)
  if ok and d then return d.complete == true end
  local okC, c = pcall(function() return map:IsObjectComplete(id) == true end)
  return okC and c
end

local function serverState(map, id)
  local ok, d = pcall(function() return map:GetServerData(id) end)
  if not (ok and d) then
    return {complete = isDone(map, id), step = nil, hp = nil, has = false}
  end
  local st = d.stateData
  return {
    complete = d.complete == true,
    step = st and tonumber(st.step) or nil,
    hp = st and tonumber(st.curHp) or nil,
    has = true
  }
end

local function breakableMeta(spawnerId)
  spawnerId = tonumber(spawnerId) or 0
  if spawnerId <= 0 then return nil end
  local cached = S.meta[spawnerId]
  if cached ~= nil then return cached or nil end
  local ok, meta = pcall(function()
    local T = CS.Azur.Gameplay.Table
    local sp = T.TDWorldSpawnerTable.GetData(spawnerId)
    if not sp then return nil end
    local item = T.TDWorldItemTable.GetData(sp.resourceId)
    if not item then return nil end
    local tpl = T.TDWorldBreakableTemplateTable.GetData(item.templateId)
    if not tpl then return nil end
    local tool = tonumber(tpl.toolTypeID) or 0
    local steps = tonumber(tpl.allStep) or 1
    local owId = tonumber(item.overwriteId) or 0
    if owId > 0 and T.TDWorldBreakableOverwriteTable then
      local ow = T.TDWorldBreakableOverwriteTable.GetData(owId)
      if ow then
        if (tonumber(ow.toolTypeID) or 0) ~= 0 then tool = tonumber(ow.toolTypeID) end
        if (tonumber(ow.allStep) or 0) > 0 then steps = tonumber(ow.allStep) end
      end
    end
    if tool ~= 0 and tool ~= 1 and tool ~= 2 then return nil end
    return {
      tool = tool,
      steps = math.max(1, math.min(20, math.floor(steps))),
      name = tostring((sp.name and sp.name.value) or sp.name or ("res#" .. tostring(spawnerId)))
    }
  end)
  cached = (ok and meta) or false
  S.meta[spawnerId] = cached
  return cached or nil
end

local function bestTools()
  local axe, pick = 0, 0
  pcall(function()
    local store = CS.Lens.Gameplay.UI.CollectionToolStore.GetStore()
    if store then
      axe = tonumber(store:GetBestToolConfigId(1)) or 0
      pick = tonumber(store:GetBestToolConfigId(2)) or 0
    end
  end)
  return {axe = axe, pick = pick}
end

local function tryInteract(map, id, kind, tool, cfgId)
  local epoch = S.epoch
  local itype = getInteractEnum(kind or 0)
  local ok = pcall(function()
    map:TryInteractObject(id, 0, false, itype, false, function(code)
      if S.epoch ~= epoch then return end
      local tNow = now()
      if tonumber(code) == 0 then
        S.tried[id] = tNow + 60.0
      else
        S.tried[id] = tNow + 8.0
      end
    end, tool or 0, cfgId or 0, nil, 0, 0)
  end)
  return ok
end

local function sendDiscover(id)
  local net = G("L_Net")
  if not net then return end
  pcall(function()
    local mg = G("MsgGenCode")
    net:sendMessage((mg and mg.CSProtoWorldObjDiscovery) or 9137, {u32s = {id}})
  end)
end

local function sendChest(map, id)
  sendDiscover(id)
  return tryInteract(map, id, 0, 0, 0)
end

local function sendStateZero(n, tool, cfgId, steps)
  local net = G("L_Net")
  if not net then return false end
  local ok = pcall(function()
    local x, y, z = n.x, n.y, n.z
    pcall(function()
      local sp = CS.ProtoHelper.ToServerPos(CS.UnityEngine.Vector3(n.x, n.y, n.z))
      if sp then x, y, z = tonumber(sp.x), tonumber(sp.y), tonumber(sp.z) end
    end)
    local itype = (tool == 0) and 2 or 1
    net:sendMessage(9133, {objs = {{
      obj = {obj_id = n.id, state_data = {step = steps or 1, complete = false, cur_hp = 0}},
      pos = {x = x, y = y, z = z},
      interact_type = itype,
      tool_type = tool,
      tool_cfg_id = cfgId or 0
    }}}, function() end, nil, {isMask = false})
  end)
  return ok
end

local function pushNode(list, id, row, extra)
  local p = row and row.Position
  if not p then return end
  local x, y, z = tonumber(p.x), tonumber(p.y), tonumber(p.z)
  if not (finite(x) and finite(y) and finite(z)) then return end
  local n = {id = id, x = x, y = y, z = z}
  if extra then
    for k, v in pairs(extra) do n[k] = v end
  end
  list[#list + 1] = n
end

-- Chests spawned at run time (daily random chests and other spawner chests) are dynamic world
-- objects: they are not in the static map index buildCache reads, but exist as live entities whose
-- WorldEntityData.worldType is a chest type. Their worldMapId is what TryInteractObject takes (the
-- game's PageRandomChestReward confirm sends exactly TryInteractObject(worldMapId)).
local CHEST_TYPES = {[18] = true, [30] = true, [32] = true, [33] = true, [34] = true, [35] = true, [52] = true}
local function liveChests(map, t)
  if S.live and (t - (S.live.at or 0)) < 1.0 then return S.live.list end
  local list = {}
  pcall(function()
    local all = CS.Lens.Gameplay.Modules.BigWorld.EntityManager.GetAllEntities()
    for i = 0, (tonumber(all and all.Count) or 0) - 1 do
      pcall(function()
        local h = all[i]
        if not (h and h:IsValid() and h.entity and h.entity.data) then return end
        local d = h.entity.data
        local wtype = -1
        pcall(function()
          local raw = d.worldType
          wtype = tonumber(raw) or tonumber(CS.System.Convert.ToInt32(raw)) or -1
        end)
        if not CHEST_TYPES[wtype] then return end
        local wid = 0
        pcall(function() wid = tonumber(d.worldMapId) or 0 end)
        if wid <= 0 then return end
        local p = d:GetPosition()
        local x, y, z = tonumber(p.x), tonumber(p.y), tonumber(p.z)
        if not (finite(x) and finite(y) and finite(z)) then return end
        list[#list + 1] = {id = wid, x = x, y = y, z = z, needActive = false, live = true}
      end)
    end
  end)
  S.live = {at = t, list = list}
  return list
end

local function buildCache(w, map, city)
  local T = CS.Azur.Gameplay.Table
  local wmt = G("C_TDWorldmapTable") or T.TDWorldmapTable
  local cache = {city = city, at = now(), items = {}, grid = {}, breaks = {}, chests = {}, oculi = {}}

  local function scan(enumName, enumNum, out, extraFn)
    local otype = getObjEnum(enumName, enumNum)
    local ok, ids = pcall(function() return map:GetObjectsIdByType(city, otype) end)
    if not (ok and ids) then return end
    local count = tonumber(ids.Count) or 0
    for i = 0, count - 1 do
      local id = tonumber(ids[i])
      if id and id > 0 then
        local okRow, row = pcall(function() return wmt.GetData(id, city) end)
        if okRow and row then
          local extra = nil
          if extraFn then
            local okX, x = pcall(extraFn, row, id)
            if not okX or x == false then extra = false else extra = x end
          end
          if extra ~= false then pushNode(out, id, row, extra) end
        end
      end
    end
  end

  -- 采集物：Item(3) + KiboEgg(31) + Wumi(163)
  scan("Item", 3, cache.items)
  scan("KiboEgg", 31, cache.items)
  scan("Wumi", 163, cache.items)

  -- 资源点：BreakableItem(12)
  scan("BreakableItem", 12, cache.breaks, function(row)
    local meta = breakableMeta(row.spawnerId)
    if not meta then return false end
    return {tool = meta.tool, steps = meta.steps, name = meta.name,
            spawner = tonumber(row.spawnerId) or 0}
  end)

  -- 宝箱：全部标准宝箱 + 已解锁的解谜宝箱（透过 isActive 过滤未解锁的）
  local chestSeen = {}
  local function addChest(n)
    if not chestSeen[n.id] then
      chestSeen[n.id] = true
      cache.chests[#cache.chests + 1] = n
    end
  end
  local chestDefs = {
    {"TreasureChest", 11, true},
    {"Chest", 30, false},
    {"ChestWooden", 32, false},
    {"ChestSilver", 33, false},
    {"ChestIron", 34, false},
    {"ChestGold", 35, false},
    {"PuzzleChestItem", 18, true},
    {"ChestEnemies", 52, true},
  }
  for _, cd in ipairs(chestDefs) do
    local tmp = {}
    scan(cd[1], cd[2], tmp, function() return {needActive = cd[3]} end)
    for i = 1, #tmp do addChest(tmp[i]) end
  end

  -- 兜底：补充 WorldMapMgr 当前已载入的活体宝箱（含清怪营地动态箱）
  pcall(function()
    local wmm = w and w.WorldMapMgr
    local units = wmm and wmm.m_AllWorldMapUnits
    if units then
      for _, u in pairs(units) do
        local ot = u and tostring(u.ObjectType or "")
        if ot:find("Chest") then
          local uid = tonumber(u.WorldMapId or u.ObjectId or 0) or 0
          if uid > 0 and not chestSeen[uid] then
            local up = u.Position
            if not up then
              local okR, row = pcall(function() return wmt.GetData(uid, city) end)
              if okR and row then up = row.Position end
            end
            if up and finite(tonumber(up.x)) and finite(tonumber(up.y)) and finite(tonumber(up.z)) then
              addChest({id = uid, x = tonumber(up.x), y = tonumber(up.y), z = tonumber(up.z), needActive = true})
            end
          end
        end
      end
    end
  end)

  -- 星瞳：Oculus(37)
  scan("Oculus", 37, cache.oculi)

  for i = 1, #cache.items do
    local n = cache.items[i]
    local gx = math.floor(n.x / CELL)
    local gz = math.floor(n.z / CELL)
    local col = cache.grid[gx]
    if not col then col = {}; cache.grid[gx] = col end
    local cell = col[gz]
    if not cell then cell = {}; col[gz] = cell end
    cell[#cell + 1] = n
  end
  return cache
end

function S.reset()
  S.epoch = (S.epoch or 0) + 1
  S.tried = {}
  S.pending = {}
  S.meta = {}
  S.cache = nil
  S.lastCity, S.nextPrune = nil, nil
  return true
end

function S.stop()
  S.reset()
  setTipFilter(false)
  return "ok"
end

-- Read-only WorldMap-ID snapshot for the native pickup pass. Pending requests
-- stay reserved until consumed/reset/pruned; this query never advances their TTL.
function S.activeIds(currentCity)
  if tonumber(currentCity) ~= S.lastCity then return "" end
  local t, seen, ids = now(), {}, {}
  local function add(id)
    if not seen[id] then seen[id] = true; ids[#ids + 1] = id end
  end
  for id, expires in pairs(S.tried) do
    if expires >= t then add(id) end
  end
  for id in pairs(S.pending) do add(id) end
  table.sort(ids)
  for i, id in ipairs(ids) do ids[i] = string.format("%.0f", id) end
  return table.concat(ids, ",")
end

-- cfg = {range, items, breakable, chests, oculus, maxSends, excludeIds}
-- excludeIds keys are WorldMap IDs, not entity/alive IDs
function S.tick(cfg)
  cfg = cfg or {}
  local excludeIds = type(cfg.excludeIds) == "table" and cfg.excludeIds or {}
  local range = tonumber(cfg.range) or 10.0
  if range < 1 then range = 1 end
  if range > 70 then range = 70 end
  local r2 = range * range

  local itemsOn     = isTrue(cfg.items)
  local breakableOn = isTrue(cfg.breakable)
  local chestsOn    = isTrue(cfg.chests)
  local oculusOn    = isTrue(cfg.oculus)
  if not (itemsOn or breakableOn or chestsOn or oculusOn) then
    S.stop()
    return "0|0|0|0|0|0|off"
  end
  if not breakableOn then S.pending = {} end

  local w, map, city, hero, pos = ctx()
  if not map or not pos then return "0|0|0|0|0|0|noctx" end
  pcall(setTipFilter, true)

  if S.lastCity ~= city then
    S.reset()
    S.lastCity = city
  end

  local t = now()
  if t >= (S.nextPrune or 0) then
    S.nextPrune = t + 60.0
    for k, exp in pairs(S.tried) do
      if exp < t then S.tried[k] = nil end
    end
    for k, p in pairs(S.pending) do
      if (t - (p.at or 0)) > 10.0 then S.pending[k] = nil end
    end
  end

  if not S.cache or S.cache.city ~= city or (t - S.cache.at) > CACHE_TTL then
    local okB, built = pcall(buildCache, w, map, city)
    if okB and type(built) == "table" then
      S.cache = built
    else
      S.cache = {city = city, at = t - CACHE_TTL + 5.0,
                 items = {}, grid = {}, breaks = {}, chests = {}, oculi = {}}
      return "0|0|0|0|0|0|nocache"
    end
  end
  local cache = S.cache

  local budget = tonumber(cfg.maxSends) or 3
  if budget < 1 then budget = 1 elseif budget > 8 then budget = 8 end

  local sent, pick, box, res, chest, ocu = 0, 0, 0, 0, 0, 0
  local note = "-"

  -- ① 上一轮 9133 的补刀：服务端确认步数走满且血量归零后，再发领奖互动
  for id, p in pairs(S.pending) do
    if sent >= budget then break end
    if not excludeIds[id] and t >= (p.at or 0) then
      local st = serverState(map, id)
      if st.complete then
        S.pending[id] = nil
        S.tried[id] = t + 60.0
      elseif st.step and st.step >= (p.steps or 1) and st.hp == 0 then
        if tryInteract(map, id, (p.tool == 0) and 2 or 1, p.tool, p.cfg) then
          S.pending[id] = nil
          S.tried[id] = t + 12.0
          sent = sent + 1
          if p.tool == 0 then box = box + 1 else res = res + 1 end
          note = "reward#" .. tostring(id)
        end
      elseif (t - (p.at or 0)) > 1.2 then
        if sendStateZero(p.n, p.tool, p.cfg, p.steps) then
          p.at = t + 0.6
          sent = sent + 1
        end
      end
    end
  end

  -- ② 宝箱：9137 发现 + 官方 TryInteractObject(InteractNormal)
  if chestsOn and sent < budget then
    local best, bestD2
    local candidates = {}
    for i = 1, #cache.chests do candidates[#candidates + 1] = cache.chests[i] end
    for _, n in ipairs(liveChests(map, t)) do candidates[#candidates + 1] = n end
    for i = 1, #candidates do
      local n = candidates[i]
      if not excludeIds[n.id] and (S.tried[n.id] or 0) < t then
        local dx, dy, dz = n.x - pos.x, n.y - pos.y, n.z - pos.z
        local d2 = dx * dx + dy * dy + dz * dz
        if d2 <= r2 and (bestD2 == nil or d2 < bestD2) then
          if not isDone(map, n.id) then
            if (not n.needActive) or isActive(map, n.id) then
              best, bestD2 = n, d2
            end
          else
            S.tried[n.id] = t + 60.0
          end
        end
      end
    end
    if best then
      S.tried[best.id] = t + 4.0
      if sendChest(map, best.id) then
        sent = sent + 1
        chest = 1
        note = "chest#" .. tostring(best.id)
      end
    end
  end

  -- ③ 采集物 Item(3) / KiboEgg(31) / Wumi(163)：按 range 动态扩充套件网格半径
  if itemsOn and sent < budget then
    local cx = math.floor(pos.x / CELL)
    local cz = math.floor(pos.z / CELL)
    local span = math.max(1, math.ceil(range / CELL))
    for gx = cx - span, cx + span do
      local col = cache.grid[gx]
      if col then
        for gz = cz - span, cz + span do
          local cell = col[gz]
          if cell then
            for i = 1, #cell do
              if sent >= budget then break end
              local n = cell[i]
              if not excludeIds[n.id] and (S.tried[n.id] or 0) < t then
                local dx, dy, dz = n.x - pos.x, n.y - pos.y, n.z - pos.z
                if dx * dx + dy * dy + dz * dz <= r2 then
                  if isDone(map, n.id) then
                    S.tried[n.id] = t + 60.0
                  elseif isActive(map, n.id) then
                    S.tried[n.id] = t + 10.0
                    if tryInteract(map, n.id, 0, 0, 0) then
                      sent = sent + 1
                      pick = pick + 1
                      note = "item#" .. tostring(n.id)
                    end
                  end
                end
              end
            end
          end
        end
      end
    end
  end

  -- ④ 资源点：木箱/陶罐直接互动；树木/矿脉走 9133 两段式
  if breakableOn and sent < budget then
    local tool = bestTools()
    for i = 1, #cache.breaks do
      if sent >= budget then break end
      local n = cache.breaks[i]
      if not excludeIds[n.id] and (S.tried[n.id] or 0) < t then
        local dx, dy, dz = n.x - pos.x, n.y - pos.y, n.z - pos.z
        if dx * dx + dy * dy + dz * dz <= r2 and isActive(map, n.id) then
          if isDone(map, n.id) then
            S.tried[n.id] = t + 60.0
          else
            local cfgId = 0
            if n.tool == 1 then cfgId = tool.axe
            elseif n.tool == 2 then cfgId = tool.pick end
            if n.tool ~= 0 and cfgId <= 0 then
              S.tried[n.id] = t + 10.0
            else
              local st = serverState(map, n.id)
              if n.tool ~= 0 and not (st.step and st.step >= (n.steps or 1) and st.hp == 0) then
                if sendStateZero(n, n.tool, cfgId, n.steps) then
                  S.tried[n.id] = t + 12.0
                  S.pending[n.id] = {n = n, tool = n.tool, cfg = cfgId, steps = n.steps, at = t + 0.35}
                  sent = sent + 1
                  res = res + 1
                  note = "state#" .. tostring(n.id)
                end
              else
                S.tried[n.id] = t + 12.0
                if tryInteract(map, n.id, (n.tool == 0) and 2 or 1, n.tool, cfgId) then
                  sent = sent + 1
                  if n.tool == 0 then box = box + 1 else res = res + 1 end
                  note = "res#" .. tostring(n.id)
                end
              end
            end
          end
        end
      end
    end
  end

  -- ⑤ 星瞳：发现 + 官方原生互动
  if oculusOn and sent < budget then
    for i = 1, #cache.oculi do
      if sent >= budget then break end
      local n = cache.oculi[i]
      if not excludeIds[n.id] and (S.tried[n.id] or 0) < t then
        local dx, dy, dz = n.x - pos.x, n.y - pos.y, n.z - pos.z
        if dx * dx + dy * dy + dz * dz <= r2 and not isDone(map, n.id) then
          if isActive(map, n.id) then
            S.tried[n.id] = t + 10.0
            sendDiscover(n.id)
            if tryInteract(map, n.id, 0, 0, 0) then
              sent = sent + 1
              ocu = ocu + 1
              note = "ocu#" .. tostring(n.id)
            end
          end
        end
      end
    end
  end

  return table.concat({sent, pick, box, res, chest, ocu, note}, "|")
end

return "ok"
