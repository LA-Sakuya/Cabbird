
local function SGet(k)
  local v = rawget(_G, k)
  if v ~= nil then return v end
  local ok, res = pcall(function() return _G[k] end)
  return ok and res or nil
end

local S = rawget(_G, "__kibo_util")
if type(S) ~= "table" or S.ver ~= 2 then
  S = {
    ver = 2,
    radar = { active = false, seq = 0, items = {}, msg = "", autoTp = false, done = false, startedAt = 0 },
    env = {
      timeHeld = false, timeBackup = nil, lastMin = -1,
      camHeld = false, camBackup = nil,
      dmgHeld = false,
    },
  }
  rawset(_G, "__kibo_util", S)
end

S.hooks = S.hooks or {}

local function now()
  local ok, v = pcall(function() return tonumber(CS.UnityEngine.Time.realtimeSinceStartup) end)
  return ok and v or 0
end

local function playerOrigin()
  local BW = CS.Lens and CS.Lens.Gameplay and CS.Lens.Gameplay.Modules and CS.Lens.Gameplay.Modules.BigWorld
  local EM = BW and BW.EntityManager
  if not EM then return nil end
  local h = EM.ControllingHeroEntity
  if not (h and h:IsValid() and h.entity and h.entity.data) then
    h = EM.MainPlayer
  end
  if not (h and h:IsValid() and h.entity and h.entity.data) then return nil end
  local p = h.entity.data:GetPosition()
  if not p then return nil end
  return { x = tonumber(p.x) or 0, y = tonumber(p.y) or 0, z = tonumber(p.z) or 0 }
end

local function collectLocalShinies(origin, outList)
  pcall(function()
    local BW = CS.Lens.Gameplay.Modules.BigWorld
    local EM = BW and BW.EntityManager
    if not (EM and EM.GetAllMonsters) then return end
    local all = EM.GetAllMonsters()
    local cnt = tonumber(all and all.Count) or 0
    for i = 0, cnt - 1 do
      pcall(function()
        local h = all[i]
        if not (h and h:IsValid() and h.entity and h.entity.data) then return end
        local d = h.entity.data
        local id = tonumber(d.entityId) or 0
        if id <= 0 or EM.IsEntityDead(id) then return end
        local flash = (d.IsFlash == true)
        local color = tonumber(d.ColorfulId) or 0
        local spec = tonumber(d.SpecialParam) or 0
        local stype = 0
        pcall(function()
          local raw = d.SpecialTypeParam
          if raw ~= nil then
            stype = tonumber(raw) or tonumber(CS.System.Convert.ToInt32(raw)) or 0
          end
        end)
        if stype == 2 or stype == 3 or stype == 5 then flash = true end
        if not (flash or color > 0 or spec > 0 or stype > 0) then return end
        local pos = d:GetPosition()
        if not pos then return end
        local wx, wy, wz = tonumber(pos.x) or 0, tonumber(pos.y) or 0, tonumber(pos.z) or 0
        local dist = math.sqrt((wx - origin.x)^2 + (wy - origin.y)^2 + (wz - origin.z)^2)
        local nm = ""
        pcall(function() nm = tostring(d.configName or "") end)
        if nm == "" or nm == "nil" then
          pcall(function()
            local gt = SGet("L_GameTpl")
            local mt = gt and gt.getMonsterTpl and gt:getMonsterTpl()
            local row = mt and mt:getTplById(tonumber(d.configId))
            if row then nm = tostring(mt:getName(row) or "") end
          end)
        end
        nm = nm:gsub("[|\r\n]", " ")
        local tag
        if stype == 5 then tag = "闪光星彩"
        elseif stype == 3 then tag = "闪光异色"
        elseif stype == 2 or flash then tag = "闪光"
        elseif stype == 4 or color > 0 then tag = "星彩"
        elseif stype == 1 then tag = "异色"
        else tag = "特殊" end
        local label = (nm ~= "" and nm ~= "nil") and (tag .. " " .. nm) or (tag .. "奇波")
        outList[#outList + 1] = { kind = 2, oid = 0, x = wx, y = wy, z = wz, dist = dist, label = label }
      end)
    end
  end)
end

-- Azur change: the server search returns at most search_count results and collectLocalShinies
-- sees only streamed monsters, so targets next to the player could be missing. __azur_collect
-- (collect.lua) adds egg map objects, dropped egg items and enemy groups marked special.
local function collectAzurExtra(stype, origin, outList)
  local ext = rawget(_G, "__azur_collect")
  if ext and ext.radarExtra then pcall(ext.radarExtra, stype, origin, outList) end
end
local function mergeDedupItems(list)
  local merged = {}
  for _, it in ipairs(list) do
    local dup = false
    for _, ex in ipairs(merged) do
      if ex.kind == it.kind then
        local dx, dy, dz = ex.x - it.x, ex.y - it.y, ex.z - it.z
        if (dx*dx + dy*dy + dz*dz) < 25.0 then
          if #it.label > #ex.label then ex.label = it.label end
          if (tonumber(ex.oid) or 0) <= 0 and (tonumber(it.oid) or 0) > 0 then ex.oid = it.oid end
          dup = true
          break
        end
      end
    end
    if not dup then merged[#merged + 1] = it end
  end
  table.sort(merged, function(a, b) return a.dist < b.dist end)
  while #merged > 30 do table.remove(merged) end
  return merged
end

function S.radarScan(category, autoTp)
  local okAll, ret = pcall(function()
    local origin = playerOrigin()
    if not origin then return "ERR|请先进入大世界" end
    local net = SGet("L_Net")
    if not (net and net.sendMessage) then return "ERR|网络服务未就绪" end

    local stype = tonumber(category) or 2
    if stype ~= 1 and stype ~= 2 and stype ~= 3 then stype = 2 end
    local label = (stype == 1 and "野生奇波蛋") or (stype == 2 and "闪光/异色奇波") or "奇波蛋与闪光奇波"

    local scale = 100
    pcall(function()
      if CS.ProtoHelper and CS.ProtoHelper.ToServerPos then
        local t = CS.ProtoHelper.ToServerPos(CS.UnityEngine.Vector3(1, 1, 1))
        if t and tonumber(t.x) and tonumber(t.x) > 0 then scale = tonumber(t.x) end
      end
    end)

    local seq = (tonumber(S.radar.seq) or 0) + 1
    local job = {
      seq = seq,
      active = true,
      done = false,
      stype = stype,
      label = label,
      autoTp = (autoTp == true),
      origin = origin,
      startedAt = now(),
      items = {},
      msg = "正在向服务端检索全图" .. label .. "...",
    }
    S.radar = job

    -- Azur change: refresh the server's egg list first; its reply lands before the search reply
    -- that runs collectAzurExtra (both go over the same connection, requested in this order).
    if stype == 1 or stype == 3 then
      local ext = rawget(_G, "__azur_collect")
      if ext and ext.refreshEggs then pcall(ext.refreshEggs) end
    end

    local mg = SGet("MsgGenCode")
    local msgId = (mg and mg.CSProtoWorldObjSearch) or 11077
    -- Azur change: S.radarParams (set from the Lua console) overrides Kibo's request values so the
    -- server limits can be probed; S.radarServer() reports what the server answered.
    local params = type(S.radarParams) == "table" and S.radarParams or {}
    local request = {
      search_type = stype,
      attribute_filter = tonumber(params.filter) or 0,
      search_count = tonumber(params.count) or 30,
      search_range = tonumber(params.range) or 500000,
    }
    job.request = request
    job.serverRows = {}
    net:sendMessage(msgId, request, function(rspData, errCode)
      if S.radar ~= job or job.done then return end
      local raw = {}
      local ecode = tonumber(errCode) or 0
      job.serverErr = ecode
      job.serverCount = 0
      pcall(function()
        local list = nil
        if rspData ~= nil then
          pcall(function() list = rspData.results or rspData.Results end)
        end
        local function lookupPetName(pid)
          pid = tonumber(pid) or 0
          if pid <= 0 then return "" end
          local nm = ""
          pcall(function()
            local gt = SGet("L_GameTpl")
            local pt = gt and gt.getPetTpl and gt:getPetTpl()
            local row = pt and pt:getTplById(pid)
            if row and pt.getName then nm = tostring(pt:getName(row) or "") end
          end)
          if nm == "" or nm == "nil" then
            pcall(function()
              local gt = SGet("L_GameTpl")
              local mt = gt and gt.getMonsterTpl and gt:getMonsterTpl()
              local row = mt and mt:getTplById(pid)
              if row and mt.getName then nm = tostring(mt:getName(row) or "") end
            end)
          end
          return nm:gsub("[|\r\n]", " ")
        end
        local function pushItem(item)
          if not item then return end
          local pos = nil
          pcall(function() pos = item.pos or item.Pos end)
          if not pos then return end
          local wx, wy, wz
          local okC, v = pcall(function() return CS.ProtoHelper.ToClientPos(pos) end)
          if okC and v and tonumber(v.x) then
            wx, wy, wz = tonumber(v.x), tonumber(v.y), tonumber(v.z)
          else
            wx = (tonumber(pos.x) or 0) / scale
            wy = (tonumber(pos.y) or 0) / scale
            wz = (tonumber(pos.z) or 0) / scale
          end
          if math.abs(wx) < 0.01 and math.abs(wy) < 0.01 and math.abs(wz) < 0.01 then return end
          local dist = math.sqrt((wx - origin.x)^2 + (wy - origin.y)^2 + (wz - origin.z)^2)
          local st = 0
          local pid = 0
          local sp = 0
          local col = 0
          local oid = 0
          pcall(function() st = tonumber(item.search_type or item.searchType) or 0 end)
          pcall(function() pid = tonumber(item.pet_id or item.petId) or 0 end)
          pcall(function() sp = tonumber(item.special_type or item.specialType) or 0 end)
          pcall(function() col = tonumber(item.color or item.Color) or 0 end)
          pcall(function() oid = tonumber(item.obj_id or item.objId) or 0 end)
          local k = (st == 1) and 1 or 2
          local nm = lookupPetName(pid)
          local full
          if k == 1 then
            full = (nm ~= "" and nm ~= "nil") and ("奇波蛋 " .. nm) or "野生奇波蛋"
          else
            local tag
            if sp == 5 then tag = "闪光星彩"
            elseif sp == 3 then tag = "闪光异色"
            elseif sp == 2 then tag = "闪光"
            elseif sp == 4 or col > 0 then tag = "星彩"
            elseif sp == 1 then tag = "异色"
            else tag = "特殊" end
            full = (nm ~= "" and nm ~= "nil") and (tag .. " " .. nm) or (tag .. "奇波")
          end
          raw[#raw + 1] = { kind = k, oid = oid, x = wx, y = wy, z = wz, dist = dist, label = full }
          job.serverCount = job.serverCount + 1
          if #job.serverRows < 60 then
            job.serverRows[#job.serverRows + 1] = string.format("type=%d pet=%d special=%d color=%d obj=%d %.0fm %s",
              st, pid, sp, col, oid, dist, full)
          end
        end
        if list then
          if type(list) == "userdata" and list.Count then
            for i = 0, list.Count - 1 do pcall(pushItem, list[i]) end
          else
            for _, item in pairs(list) do pcall(pushItem, item) end
          end
        end
      end)
      if stype == 2 or stype == 3 then
        collectLocalShinies(origin, raw)
      end
      collectAzurExtra(stype, origin, raw)
      job.items = mergeDedupItems(raw)
      job.done = true
      job.active = false
      if #job.items > 0 then
        job.msg = string.format("雷达命中 %d 个%s（最近 %.0fm，服务端 %d 个）", #job.items, label,
          job.items[1].dist, job.serverCount)
      elseif ecode ~= 0 then
        job.msg = string.format("当前未发现%s（服务端返回 %d）", label, ecode)
      else
        job.msg = "当前地图未发现" .. label
      end
    end)

    return "PENDING|" .. job.msg
  end)
  if okAll then return ret end
  return "ERR|" .. tostring(ret or "雷达检索失败"):gsub("^.-:%d+:%s*", "")
end

-- Diagnostic: the last server search request and every row it returned.
function S.radarServer()
  local job = S.radar
  if type(job) ~= "table" or not job.request then return "no radar request yet" end
  local r = job.request
  local lines = {string.format("request type=%d count=%d range=%d filter=%d; reply %s, err=%s, rows=%s",
    r.search_type, r.search_count, r.search_range, r.attribute_filter,
    job.serverErr ~= nil and "received" or "pending/timeout", tostring(job.serverErr), tostring(job.serverCount))}
  for _, row in ipairs(job.serverRows or {}) do lines[#lines + 1] = row end
  return table.concat(lines, "\n")
end

function S.radarPoll()
  local job = S.radar
  if type(job) ~= "table" then return "IDLE" end
  if not job.done then
    if job.active and (now() - (job.startedAt or 0)) >= 4.2 then
      local raw = {}
      if job.stype == 2 or job.stype == 3 then
        if job.origin then collectLocalShinies(job.origin, raw) end
      end
      if job.origin then collectAzurExtra(job.stype, job.origin, raw) end
      job.items = mergeDedupItems(raw)
      job.done = true
      job.active = false
      if #job.items > 0 then
        job.msg = string.format("本地补充命中 %d 个%s（最近 %.0fm）", #job.items, job.label, job.items[1].dist)
      else
        job.msg = "服务端检索超时，当前区域未发现目标"
      end
    else
      return "PENDING|" .. tostring(job.msg or "")
    end
  end
  local b = job.items and job.items[1]
  if b then
    return string.format("DONE|%d|%d|%.3f|%.3f|%.3f|%s",
      #job.items, job.autoTp and 1 or 0, b.x, b.y, b.z, tostring(job.msg or ""))
  end
  return string.format("DONE|0|0|0|0|0|%s", tostring(job.msg or "未发现目标"))
end

function S.radarDump()
  local job = S.radar
  if type(job) ~= "table" or type(job.items) ~= "table" or #job.items == 0 then return "" end
  local lines = {}
  for _, it in ipairs(job.items) do
    lines[#lines + 1] = string.format("%d|%.2f|%.2f|%.2f|%.1f|%d|%s",
      tonumber(it.kind) or 2, tonumber(it.x) or 0, tonumber(it.y) or 0,
      tonumber(it.z) or 0, tonumber(it.dist) or 0, tonumber(it.oid) or 0,
      tostring(it.label or ""))
  end
  return table.concat(lines, "\n")
end

function S.openPage(page)
  local okAll, ret = pcall(function()
    local ui = SGet("L_UI")
    if not (ui and ui.open) then return "ERR|界面管理器未就绪" end
    page = tostring(page or "")
    if page == "shop" then
      ui:open("PageShopUI")
      return "OK|已打开随身商城"
    elseif page == "entrust_shop" then
      local gct = SGet("L_GameConstTpl")
      local lc = SGet("L_Const")
      if not (gct and lc and lc.GameTplType) then return "ERR|委托商店配置未就绪" end
      local id = gct:getData("DUNGEON_SHOPGROUPID", lc.GameTplType.int)
      ui:open("pageShop", { shopId = id, isEntrustShop = true })
      return "OK|已打开随身委托商店"
    elseif page == "cook" then
      pcall(function()
        local cs = SGet("L_CookStore")
        if cs and rawget(cs, "__kibo_origProf") == nil then
          local originalRaw = rawget(cs, "getProficiency")
          local orig = originalRaw or cs.getProficiency
          rawset(cs, "__kibo_origProf", orig)
          local wrapper = function(store, cookId)
            local fn = rawget(store, "__kibo_origProf") or orig
            local val = fn and fn(store, cookId) or 0
            local okN, need = pcall(function()
              local gt = SGet("L_GameTpl")
              local tpl = gt and gt:getFoodCookTpl()
              return tpl and tpl:getProficiency(tpl:getTplById(cookId))
            end)
            if okN and tonumber(need) and (tonumber(val) or 0) < tonumber(need) then
              return tonumber(need)
            end
            return val
          end
          S.hooks[#S.hooks + 1] = {target=cs, key="getProficiency", original=originalRaw, wrapper=wrapper, cache="__kibo_origProf"}
          rawset(cs, "getProficiency", wrapper)
        end
      end)
      ui:open("pageCook")
      return "OK|已打开随身烹饪锅（已解锁批量制作）"
    elseif page == "mail" then
      ui:open("pageMail")
      return "OK|已打开随身邮箱"
    elseif page == "formation" then
      pcall(function()
        local cls = require("ui.pages.formation.pageFormationMain")
        if type(cls) == "table" then
          if not S.formationPinned then
            S.formationPinned = true
            S.originalPinnedFormation = rawget(_G, "__kibo_pinned_formation")
            S.pageLoaded = package and package.pageLoaded
            S.originalLoadedFormation = S.pageLoaded and S.pageLoaded["ui.pages.formation.pageFormationMain"]
          end
          rawset(_G, "__kibo_pinned_formation", cls)
          if package and type(package.pageLoaded) == "table" then
            package.pageLoaded["ui.pages.formation.pageFormationMain"] = cls
          end
          if not rawget(cls, "__kibo_check_bypass") then
            rawset(cls, "__kibo_check_bypass", true)
            if rawget(cls, "__kibo_origCheck") == nil then
              rawset(cls, "__kibo_origCheck", rawget(cls, "check") or cls.check)
            end
            local wrapper = function(self, options, callback)
              if type(callback) == "function" then callback(true) end
            end
            S.hooks[#S.hooks + 1] = {target=cls, key="check", original=rawget(cls, "check"), wrapper=wrapper, cache="__kibo_origCheck", flag="__kibo_check_bypass"}
            rawset(cls, "check", wrapper)
          end
        end
      end)
      ui:open("pageFormationMain", { ignoreProxyType = true, failure_jump = true })
      return "OK|已打开随身编队换人"
    elseif page == "pet_box" then
      ui:open("pagePetBox")
      return "OK|已打开随身奇波箱"
    elseif page == "home_center" then
      ui:open("pageHomeCenterNew")
      return "OK|已打开随身家园中枢"
    elseif page == "home_science" then
      ui:open("pageHomeScienceEnter", { isTopLayer = true })
      return "OK|已打开随身家园科技台"
    elseif page == "quick_product" then
      ui:open("pageProduct_Quick")
      return "OK|已打开随身快捷制作台"
    end
    return "ERR|未知面板"
  end)
  if okAll then return ret end
  return "ERR|" .. tostring(ret or "打开面板失败"):gsub("^.-:%d+:%s*", "")
end

function S.starHeal()
  local okAll, ret = pcall(function()
    local sh = SGet("L_StarHealingStore")
    if not (sh and sh.req_CSProtoWorldMapActiveBehavior) then
      return "ERR|星脉恢复服务未就绪"
    end
    local inBattle = false
    pcall(function()
      local bs = SGet("L_BattleStore")
      if bs and bs.getIsInBattle and bs:getIsInBattle() then inBattle = true end
      local bdm = SGet("L_BattleDataManager")
      if bdm and bdm.checkPlayerBattle and bdm:checkPlayerBattle() then inBattle = true end
    end)
    if inBattle then
      return "ERR|战斗中无法使用星脉恢复（请先脱战）"
    end
    local curCharge = nil
    pcall(function()
      local ch = sh.data and sh.data.charge
      if ch and ch.cur_value ~= nil then curCharge = tonumber(ch.cur_value) end
    end)
    if curCharge ~= nil and curCharge <= 0 then
      return "ERR|星脉愈力不足（当前 0）或尚未解锁星脉治愈"
    end
    local knownFull = false
    pcall(function()
      local BW = CS.Lens and CS.Lens.Gameplay and CS.Lens.Gameplay.Modules and CS.Lens.Gameplay.Modules.BigWorld
      local EM = BW and BW.EntityManager
      local MFU = CS.Lens and CS.Lens.Gameplay and CS.Lens.Gameplay.Utility and CS.Lens.Gameplay.Utility.MyFloatUtility
      local function toNum(v)
        if type(v) == "number" then return v end
        if v == nil then return nil end
        if MFU and MFU.GetFloat then
          local okF, fv = pcall(MFU.GetFloat, v)
          if okF and type(fv) == "number" then return fv end
        end
        return tonumber(v)
      end
      local checked, anyNeed = 0, false
      local function inspectHero(h)
        if not (h and h:IsValid() and h.entity and h.entity.data) then return end
        local d = h.entity.data
        local id = tonumber(d.entityId) or 0
        if id > 0 and EM.IsEntityDead and EM.IsEntityDead(id) then
          checked = checked + 1; anyNeed = true; return
        end
        local ap = d.aliveProperty
        if not ap then return end
        local mx = toNum(ap.TotalHp) or toNum(ap.maxHp) or toNum(ap.luaMaxHp) or 0
        local cur = toNum(ap.hp) or toNum(ap.luaHp) or 0
        if mx > 0 then
          checked = checked + 1
          if cur < mx - 0.5 then anyNeed = true end
        end
      end
      if EM then
        local allH = EM.GetAllHeroes and EM.GetAllHeroes()
        local cnt = tonumber(allH and allH.Count) or 0
        for i = 0, cnt - 1 do pcall(inspectHero, allH[i]) end
        if checked == 0 then pcall(inspectHero, EM.ControllingHeroEntity or EM.MainPlayer) end
      end
      local shm = SGet("L_StarHealingManager")
      if shm and shm.checkHealingValid then
        local okV, valid = pcall(function() return shm:checkHealingValid() end)
        if okV and valid == false then anyNeed = true end
      end
      if checked > 0 and not anyNeed then knownFull = true end
    end)
    if knownFull then
      return "OK|全队当前已满血，无需恢复"
    end
    sh:req_CSProtoWorldMapActiveBehavior(function() end)
    if curCharge ~= nil then
      return string.format("OK|已触发随身星脉恢复（星愈力 %.0f）", curCharge)
    end
    return "OK|已触发随身星脉全队满血恢复"
  end)
  if okAll then return ret end
  return "ERR|星脉恢复失败"
end

function S.unlockFog()
  local okAll, ret = pcall(function()
    local mgr = SGet("C_MapManager")
      or (CS.Lens and CS.Lens.Gameplay and CS.Lens.Gameplay.Modules
          and CS.Lens.Gameplay.Modules.Azur and CS.Lens.Gameplay.Modules.Azur.AzurWorld
          and CS.Lens.Gameplay.Modules.Azur.AzurWorld.MapMgr)
    if not (mgr and mgr.GetMapStore) then return "ERR|地图管理器未就绪" end
    local store = mgr:GetMapStore()
    if not (store and store.setUnlockAllArea) then return "ERR|地图存档未就绪" end
    store:setUnlockAllArea()
    return "OK|已点亮全图区域迷雾（重开大地图生效）"
  end)
  if okAll then return ret end
  return "ERR|点亮迷雾失败"
end

function S.cycleWeather()
  local okAll, ret = pcall(function()
    local rw = SGet("C_RealWeather")
    if not (rw and rw.GetWeatherList) then return "ERR|天气系统未就绪" end
    pcall(function()
      local wm = SGet("L_WeatherManager")
      if wm and wm.refreshWeatherList then wm:refreshWeatherList() end
    end)
    local list = rw.GetWeatherList()
    local cnt = tonumber(list and list.Count) or 0
    if cnt <= 0 then return "ERR|当前场景无可切换天气" end
    local names = {}
    for i = 0, cnt - 1 do names[#names + 1] = tostring(list[i]) end
    local cur = tostring(rw.GetCurWeatherName() or "")
    local idx = 0
    for i = 1, #names do if names[i] == cur then idx = i end end
    local nextName = names[(idx % #names) + 1]
    local okSet = pcall(function() rw.SetWeather(nextName) end)
    if not okSet then
      pcall(function() rw.SetWeather((tonumber(rw.GetCurWeather()) or 0) + 1) end)
    end
    return "OK|已切换天气：" .. nextName
  end)
  if okAll then return ret end
  return "ERR|切换天气失败"
end

function S.toggleGizmos()
  local okAll, ret = pcall(function()
    local pm = SGet("L_PlayerManager")
    if not (pm and pm.switchCollectGizmos) then return "ERR|玩家管理器未就绪" end
    pm:switchCollectGizmos()
    return "OK|已切换采集物轮廓显示"
  end)
  if okAll then return ret end
  return "ERR|切换采集物轮廓失败"
end

local CAM_KEYS = {
  "lookAtCameraIgnore",
  "huizhengIgnore", "timelineIgnore", "herotimelineIgnore", "pettimelineIgnore",
  "petTogetherSkillIgnore", "switchFovTimelineIgnore", "petZhihuiIgnore",
  "breakIgnore", "resetIgnore", "bossParametersIgnore",
}

function S.applyEnv(lockTime, timeMin, noCam, hideDmg)
  local E = S.env
  local errors = {}
  local function apply(name, fn)
    local ok, err = pcall(fn)
    if not ok then errors[#errors + 1] = name .. ":" .. tostring(err):gsub("[|\r\n]", " ") end
  end

  apply("time", function()
    if lockTime then
      local gt = SGet("C_GameTime")
      if not gt then return end
      if E.timeHeld and E.timeTarget ~= gt then
        E.timeTarget.SetTimeOfDayTickFactor(E.timeBackup)
        E.timeHeld = false
      end
      if not E.timeHeld then
        local value = tonumber(gt.GetTimeOfDayTickFactor())
        assert(value ~= nil, "time_factor_unavailable")
        E.timeBackup, E.timeTarget, E.timeHeld = value, gt, true
      end
      local m = math.max(0, math.min(1439, tonumber(timeMin) or 720))
      gt.SetTimeOfDayTickFactor(0)
      gt.SetVirTimeWithMinute(m)
      E.lastMin = m
    elseif E.timeHeld then
      E.timeTarget.SetTimeOfDayTickFactor(E.timeBackup)
      E.timeHeld, E.timeBackup, E.timeTarget, E.lastMin = false, nil, nil, -1
    end
  end)

  apply("camera", function()
    local function restoreCamera()
      for key, value in pairs(E.camBackup or {}) do E.camTarget[key] = value end
      E.camHeld, E.camBackup, E.camTarget = false, nil, nil
    end
    if noCam then
      local cm = SGet("C_CameraManager")
        or (CS.Lens and CS.Lens.Framework and CS.Lens.Framework.Managers
            and CS.Lens.Framework.Managers.CameraManager)
      if not cm then return end
      if E.camHeld and E.camTarget ~= cm then restoreCamera() end
      if not E.camHeld then
        E.camBackup, E.camTarget, E.camHeld = {}, cm, true
        for _, key in ipairs(CAM_KEYS) do
          local ok, value = pcall(function() return cm[key] end)
          if ok and type(value) == "boolean" then E.camBackup[key] = value end
        end
      end
      for key in pairs(E.camBackup) do cm[key] = true end
    elseif E.camHeld then
      restoreCamera()
    end
  end)

  apply("damage_text", function()
    if hideDmg then
      local bu = SGet("C_BattleUIManager")
        or (CS.Lens and CS.Lens.Gameplay and CS.Lens.Gameplay.Modules
            and CS.Lens.Gameplay.Modules.BigWorld.UI
            and CS.Lens.Gameplay.Modules.BigWorld.UI.UIManager)
      if not (bu and type(bu.SetDamageTextState) == "function") then return end
      if E.dmgHeld and E.dmgTarget ~= bu then
        E.dmgTarget.SetDamageTextState(E.dmgBackup)
        E.dmgHeld = false
      end
      if not E.dmgHeld then
        -- dump 1.0: UI.UIManager.get_s_damage_text_show(), public static Boolean.
        local ok, value = pcall(function() return bu.s_damage_text_show end)
        if not ok or type(value) ~= "boolean" then
          value = bu.get_s_damage_text_show()
        end
        assert(type(value) == "boolean", "damage_text_state_unavailable")
        E.dmgTarget, E.dmgBackup, E.dmgHeld = bu, value, true
      end
      bu.SetDamageTextState(false)
    elseif E.dmgHeld then
      E.dmgTarget.SetDamageTextState(E.dmgBackup)
      E.dmgHeld, E.dmgTarget, E.dmgBackup = false, nil, nil
    end
  end)
  return #errors == 0 and "ok" or ("ERR|" .. table.concat(errors, ";"))
end

function S.stopRadar()
  local job = S.radar
  if type(job) == "table" then job.active, job.done = false, true end
  S.radar = {active=false, done=true, reported=true, items={}, msg="", autoTp=false}
  return "ok"
end

function S.stop()
  S.stopRadar()
  local result = S.applyEnv(false, 720, false, false)
  for i = #S.hooks, 1, -1 do
    local hook = S.hooks[i]
    if rawget(hook.target, hook.key) == hook.wrapper then
      rawset(hook.target, hook.key, hook.original)
    end
    rawset(hook.target, hook.cache, nil)
    if hook.flag then rawset(hook.target, hook.flag, nil) end
    S.hooks[i] = nil
  end
  if S.formationPinned then
    rawset(_G, "__kibo_pinned_formation", S.originalPinnedFormation)
    if S.pageLoaded then
      S.pageLoaded["ui.pages.formation.pageFormationMain"] = S.originalLoadedFormation
    end
    S.formationPinned, S.originalPinnedFormation = false, nil
    S.pageLoaded, S.originalLoadedFormation = nil, nil
  end
  return result
end

return rawget(_G, "__kibo_util") and "ok" or "fail"
