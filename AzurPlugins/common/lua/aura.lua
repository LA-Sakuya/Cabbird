
local function G(k) return rawget(_G, k) end
local S = G("__kibo_aura")
if type(S) ~= "table" or S.ver ~= 3 then
  S = {ver = 3, killFlash = false, killColorful = false, recent = {}, refl = {}}
  rawset(_G, "__kibo_aura", S)
end
S.recent = S.recent or {}
S.refl = S.refl or {}
S.locks = S.locks or {}

local ELEMENT_ID = 705283724
local RETRY_SECONDS = 0.25
local MAX_BURST_HITS = 24   -- default hits per target per pass (callers may pass 1..64)
-- "Keep 1 HP": the game's own HP lock (AliveProperty.AddLockHpData, percent in 1/10000),
-- 1 = 0.01%, the smallest lock the game supports. Monsters with several HP bars (hpCount > 1) get the
-- total-HP lock (lockTotalHp), otherwise the lock would hold the first bar
local KEEP_PERCENT = 1

local function now()
  local ok, v = pcall(function() return tonumber(CS.UnityEngine.Time.realtimeSinceStartup) end)
  return ok and v or 0
end

local function finite(v)
  return type(v) == "number" and v == v and v ~= math.huge and v ~= -math.huge
end

local function toNumber(utility, value)
  if type(value) == "number" then return value end
  if value == nil then return nil end
  local ok, r = pcall(function() return utility.GetFloat(value) end)
  if ok and type(r) == "number" then return r end
  return tonumber(value)
end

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

  local legacy = assert(refl.parseLegacy, "parse_missing")
  local args = CS.System.Array.CreateInstance(typeof(CS.System.Object), 4)
  args[0] = config; args[3] = verify
  local skill = CS.System.Array.CreateInstance(typeof(CS.System.Int32), 1); skill[0] = 0
  CS.System.Array.Copy(skill, 0, args, 1, 1)
  local src = CS.System.Array.CreateInstance(typeof(CS.System.UInt64), 1); src[0] = 0
  CS.System.Array.Copy(src, 0, args, 2, 1)
  legacy:Invoke(element, flags, nil, args, nil)
end

local function hpSnapshot(d, MFU)
  local ap = assert(d.aliveProperty, "no_ap")
  local hp = tonumber(ap.hp)
  local total = tonumber(ap.TotalHp)
  if type(hp) ~= "number" or type(total) ~= "number" then
    hp = toNumber(MFU, ap.hp)
    total = toNumber(MFU, ap.TotalHp)
  end
  return {hp = hp or 0, total_hp = total or 0, hp_index = tonumber(ap.hpIndex) or 0}
end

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

-- Rare species (pet table petrare >= 8: 星云伊欧, 绒心布里尼, 阿玛尔蒂亚, 柯瑞夏 ...) carry no shiny flags,
-- so they are protected like special individuals: skipped unless "kill colorful" is on.
local RARE_MIN = 8
local rareByConfig = {}
local function rareMonster(d)
  local config = 0
  pcall(function() config = tonumber(d.configId) or 0 end)
  local cached = rareByConfig[config]
  if cached ~= nil then return cached end
  local rare = false
  pcall(function()
    local T = CS.Azur.Gameplay.Table
    local pet = 0
    pcall(function() pet = tonumber(d.config.petId) or 0 end)
    if pet <= 0 and config > 0 then
      local enemy = T.TDEnemyTable.GetData(config, false)
      if not enemy then
        local pack = T.TDEnemyPackTable.GetData(config, false)
        local enemyId = pack and tonumber(pack.enemyId) or 0
        if enemyId > 0 then enemy = T.TDEnemyTable.GetData(enemyId, false) end
      end
      pet = enemy and tonumber(enemy.petId) or 0
    end
    if pet > 0 then
      local row = T.TDPetTable.GetData(pet, false)
      rare = row ~= nil and (tonumber(row.petrare) or 0) >= RARE_MIN
    end
  end)
  if config > 0 then rareByConfig[config] = rare end
  return rare
end

-- Remove every HP lock this aura added, so the monsters can die again
local function unlockAll()
  local EM = CS.Lens.Gameplay.Modules.BigWorld.EntityManager
  for key, lock in pairs(S.locks) do
    pcall(function()
      local h = EM.GetEntity(lock.id)
      if h and h:IsValid() and h.entity and h.entity.data and tostring(h.entity.data.UUID) == lock.uuid then
        h.entity.data.aliveProperty:RemoveLockHpData(lock.lid)
      end
    end)
    S.locks[key] = nil
  end
end

local function multiBar(ap)
  return (tonumber(ap.hpCount) or 0) > 1
end

local function keepFloor(ap)
  local maxHp = tonumber(multiBar(ap) and ap.totalMaxHp or ap.maxHp) or 0
  return math.ceil(maxHp * KEEP_PERCENT / 10000)
end

function S.pass(radius, maxTargets, killFlash, killColorful, maxHits, keepHp)
  local okAll, ret = pcall(function()
    S.killFlash = (tonumber(killFlash) or 0) == 1
    S.killColorful = (tonumber(killColorful) or 0) == 1
    S.keepHp = (tonumber(keepHp) or 0) == 1
    if not S.keepHp and next(S.locks) ~= nil then unlockAll() end
    -- Forget locks on monsters that died or streamed out
    for key, lock in pairs(S.locks) do
      local h = CS.Lens.Gameplay.Modules.BigWorld.EntityManager.GetEntity(lock.id)
      if not (h and h:IsValid()) then S.locks[key] = nil end
    end
    radius = tonumber(radius) or 25
    maxTargets = tonumber(maxTargets) or 8
    if radius < 1 then radius = 1 end
    if radius > 200 then radius = 200 end
    if maxTargets < 1 then maxTargets = 1 end
    if maxTargets > 20 then maxTargets = 20 end

    local BW = CS.Lens.Gameplay.Modules.BigWorld
    local EM = BW.EntityManager
    local MFU = CS.Lens.Gameplay.Utility.MyFloatUtility
    local kinds, camps, alive = BW.EEntityType, BW.ECampType, BW.EEntityAliveState
    local refl = S.refl

    local function entity(handle)
      if not handle or not handle:IsValid() then return nil end
      local e = handle.entity
      if not e or not e.data then return nil end
      return e, e.data
    end

    local function shinyInfo(d)
      local flash, colorful, special, stype = false, 0, 0, 0
      pcall(function() flash = (d.IsFlash == true) end)
      pcall(function() colorful = tonumber(d.ColorfulId) or 0 end)
      pcall(function() special = tonumber(d.SpecialParam) or 0 end)
      pcall(function()
        local raw = d.SpecialTypeParam
        if raw ~= nil then
          stype = tonumber(raw) or 0
          if stype == 0 then
            local ok2, iv = pcall(function() return tonumber(CS.System.Convert.ToInt32(raw)) end)
            if ok2 and iv then stype = iv end
          end
        end
      end)
      if stype == 2 or stype == 3 or stype == 5 then flash = true end
      if stype == 1 or stype == 3 or stype == 4 or stype == 5 then
        if colorful == 0 then colorful = stype end
      end
      if special == 0 and rareMonster(d) then special = 1 end
      return flash, colorful, special
    end

    local function isTarget(d)
      local monster = d.entityType == kinds.Monster
        or d.entityType == kinds.KiBoMonster or d.entityType == kinds.KiBoBoss
      local hostile = d.campType == camps.Monster or d.campType == camps.Monster2
      if not (monster and hostile) then return false end
      local pet, config, name = 0, 0, ""
      pcall(function() pet = tonumber(d.config.petId) or 0 end)
      pcall(function() config = tonumber(d.configId) or 0 end)
      pcall(function() name = tostring(d.configName or "") end)
      return not blockedMonster(pet, config, name)
    end

    local me = EM.ControllingHeroEntity
    local _, md = entity(me)
    if not md then me = EM.MainPlayer; _, md = entity(me) end
    if not md then return "0|0|0" end
    local selfId = tonumber(md.entityId)
    if not selfId or selfId <= 0 then return "0|0|0" end
    if md.aliveState ~= alive.Alive or EM.IsEntityDead(selfId) then return "0|0|0" end

    local config = refl.skillConfig or BW.SkillConfigManager.GetElement(ELEMENT_ID)
    if not (config and config.isValid) then return "0|0|0" end
    refl.skillConfig = config

    local pool = CS.Lens.Framework.ClassManager
    local damageElemType = refl.damageElemType or typeof(BW.DamageElement)
    refl.damageElemType = damageElemType
    local formula104 = refl.formula104 or BW.BattleConfigManager.elementFormulaConfig:GetId(104)
    refl.formula104 = formula104
    local defaultCollision = refl.defaultCollision or BW.AddElementStruct.DEFAULT.collisionInfo
    refl.defaultCollision = defaultCollision
    local gmVerifyType = CS.Protocal.Cs.SkillVerifyType.SkillVerifyTypeGM
    local TimeUtility = CS.Azur.Gameplay.Core.Misc.TimeUtility

    local function singleHit(handle, opOffset)
      local element = assert(pool.Get(damageElemType), "no_elem")
      local handedOff = false
      local baseOut = 0
      local ok, err = pcall(function()
        element.isRemote = false; element.RemoveWhenSwitchClient = false
        element.uniqueId = 0; element.parentUniqueId = 0
        element:SetExecutor(me, handle, me, nil)

        local verify = CS.CustomBattleVerifyInfo()
        verify.skillVerifyType = gmVerifyType
        verify.opTime = math.floor(TimeUtility.NowMillisecond) + (opOffset or 0)
        parseElement(element, config, verify, refl)

        element.numberLayers = 1
        element:SetCurrentCollisionInfo(defaultCollision)

        -- 保留 705283724 的真实倍率，不再虚标 params[0]（服务端会无视虚标且会把多段和客户端血条卡死），
        -- 改为单轮按目标剩余血量连发多段真实满额伤害，让服务端每段都实打实扣血！
        local original = element.functionParams
        if original and original.Count > 0 and formula104 then
          local targetData = handle.entity.data
          local b = toNumber(MFU, BW.FormulaUtility.Calculate(formula104, element, original, md, targetData, md))
          if finite(b) and b > 0 then baseOut = b end
        end

        handedOff = true
        handle.entity:Execute(element)
      end)
      if not handedOff then pool.Free(element) end
      assert(ok, err)
      return baseOut
    end

    local origin = md:GetPosition()
    if not origin then return "0|0|0" end
    local r2 = radius * radius
    local all = (EM.GetAllMonsters and EM.GetAllMonsters()) or EM.GetAllEntities()
    local count = tonumber(all and all.Count) or 0

    local nowT = now()
    for k, t in pairs(S.recent) do
      if nowT < t or nowT - t > 30 then S.recent[k] = nil end
    end

    local seen, cands = {}, {}
    local shinySkipped = 0
    for i = 0, count - 1 do
      pcall(function()
        local _, d = entity(all[i])
        if not d or not isTarget(d) then return end
        local id = tonumber(d.entityId)
        if not id or id <= 0 or id == selfId or seen[id] then return end
        seen[id] = true
        if d.aliveState ~= alive.Alive or EM.IsEntityDead(id) then return end

        local flash, colorful, special = shinyInfo(d)
        if (flash and not S.killFlash) or ((colorful > 0 or special > 0) and not S.killColorful) then
          shinySkipped = shinySkipped + 1
          return
        end

        local p = d:GetPosition()
        if not p then return end
        local d2 = (origin.x - p.x) ^ 2 + (origin.y - p.y) ^ 2 + (origin.z - p.z) ^ 2
        if d2 > r2 then return end
        local hp = hpSnapshot(d, MFU)
        if hp.hp <= 0 and hp.total_hp <= 0 and hp.hp_index <= 0 then return end
        local key = tostring(id) .. ":" .. tostring(d.UUID)
        -- Already locked and down to the kept HP: nothing left to do, leave room for other targets
        local lock = S.locks[key]
        if S.keepHp and lock and lock.total == multiBar(d.aliveProperty) and hp.hp <= keepFloor(d.aliveProperty) then
          return
        end
        cands[#cands + 1] = {id = id, uuid = tostring(d.UUID), key = key, d2 = d2, hp = hp}
      end)
    end
    table.sort(cands, function(a, b) return a.d2 < b.d2 end)

    local selected, hit, dead, firstErr = 0, 0, 0, ""
    for _, t in ipairs(cands) do
      if selected >= maxTargets then break end
      local last = S.recent[t.key]
      if not (last and nowT - last < RETRY_SECONDS) then
        local okH, errH = pcall(function()
          local h = EM.GetEntity(t.id)
          local _, d = entity(h)
          if not d or tostring(d.UUID) ~= t.uuid or not isTarget(d)
             or d.aliveState ~= alive.Alive or EM.IsEntityDead(t.id) then return end
          local flash, colorful, special = shinyInfo(d)
          if (flash and not S.killFlash) or ((colorful > 0 or special > 0) and not S.killColorful) then return end
          local hp = hpSnapshot(d, MFU)
          if hp.hp <= 0 and hp.total_hp <= 0 and hp.hp_index <= 0 then return end
          selected = selected + 1
          S.recent[t.key] = nowT
          local floor = 0
          if S.keepHp then
            local ap = d.aliveProperty
            local total = multiBar(ap)
            local lock = S.locks[t.key]
            if lock and lock.total ~= total then
              ap:RemoveLockHpData(lock.lid)
              lock = nil
            end
            if not lock then
              local lid = ap:AddLockHpData(KEEP_PERCENT, 10000, total)
              S.locks[t.key] = {id = t.id, uuid = t.uuid, lid = lid, total = total}
            end
            floor = keepFloor(d.aliveProperty)
          end
          local base = singleHit(h, 0)
          hit = hit + 1
          -- The formula estimate ignores defence and resistances, so plan half again as many hits
          -- (each extra one stops as soon as the target is dead).
          local burst = math.floor(tonumber(maxHits) or MAX_BURST_HITS)
          if burst < 1 then burst = 1 elseif burst > 64 then burst = 64 end
          local want = (base > 0) and (math.ceil((hp.hp + 1) / base * 1.5) + 1) or burst
          if want > burst then want = burst end
          for k = 2, want do
            local hCur = EM.GetEntity(t.id)
            local _, dCur = entity(hCur)
            if not dCur or dCur.aliveState ~= alive.Alive or EM.IsEntityDead(t.id) then break end
            local hpCur = hpSnapshot(dCur, MFU)
            if hpCur.hp <= floor then break end
            singleHit(hCur, k)
            hit = hit + 1
          end
          local _, after = entity(EM.GetEntity(t.id))
          if not after or after.aliveState == alive.Dead or after.aliveState == alive.Dying
             or EM.IsEntityDead(t.id) then
            dead = dead + 1
          end
        end)
        if not okH and firstErr == "" then
          firstErr = tostring(errH or "hit_err"):gsub("[\r\n|]", " ")
        end
      end
    end
    return string.format("%d|%d|%d|%s", hit, dead, shinySkipped, firstErr)
  end)
  if okAll then return ret end
  return "0|0|0|" .. tostring(ret or "pass_err"):gsub("[\r\n|]", " ")
end

-- Kibo ring against an NPC (ClientKiboDuelType.KiboRing_PVE only, never a mode with a real opponent):
-- kill = hit every enemy kibo that is on the field with the aura's damage element until it dies;
-- guard = lock the HP of our kibo on the field at 100% with the game's own HP lock.
-- Both verified live 2026-12-07: the server settles the match as a win with rewards.
local RING_PVE = 5
local RING_REGULAR = 4            -- KiboDuelArenaStatus.KiboDuelArenaStatusRegular
local DUEL_MAX_HITS = 64          -- upper bound for the per-pass hit setting
S.duelGuards = S.duelGuards or {}

local function enumInt(v)
  local n = tonumber(v)
  if n then return n end
  local ok, iv = pcall(function() return tonumber(CS.System.Convert.ToInt32(v)) end)
  return ok and iv or -1
end

local function releaseGuards()
  local EM = CS.Lens.Gameplay.Modules.BigWorld.EntityManager
  for key, lock in pairs(S.duelGuards) do
    pcall(function()
      local h = EM.GetEntity(lock.id)
      if h and h:IsValid() and tostring(h.entity.data.UUID) == lock.uuid then
        h.entity.data.aliveProperty:RemoveLockHpData(lock.lid)
      end
    end)
    S.duelGuards[key] = nil
  end
end

function S.duel(kill, guard, maxHits)
  local okAll, ret = pcall(function()
    kill = (tonumber(kill) or 0) == 1
    maxHits = math.floor(tonumber(maxHits) or 24)
    if maxHits < 1 then maxHits = 1 elseif maxHits > DUEL_MAX_HITS then maxHits = DUEL_MAX_HITS end
    guard = (tonumber(guard) or 0) == 1
    local BW = CS.Lens.Gameplay.Modules.BigWorld
    local API = BW.KiboDuelAPI
    if not guard and next(S.duelGuards) ~= nil then releaseGuards() end
    if not (API.IsInKiBoArena() and enumInt(API.kiboDuelType) == RING_PVE) then
      S.duelGuards = {}
      return "idle|0|0|"
    end
    local EM = BW.EntityManager
    if guard then
      local own = API.GetKiboArenaSelfInFightEntityIds()
      for i = 0, (own and own.Count or 0) - 1 do
        local id = own[i]
        local h = EM.GetEntity(id)
        local d = h and h:IsValid() and h.entity and h.entity.data
        if d then
          local uuid = tostring(d.UUID)
          local key = tostring(id) .. ":" .. uuid
          if not S.duelGuards[key] then
            S.duelGuards[key] = {id = id, uuid = uuid, lid = d.aliveProperty:AddLockHpData(10000, 10000, false)}
          end
        end
      end
    end
    if not kill then return "run|0|0|" end
    local refl = S.refl
    if not refl.duelAccess then
      xlua.private_accessible(API)
      refl.duelAccess = true
    end
    local mgr = API.m_CurKiboDuelMgr
    if not mgr then return "idle|0|0|" end
    if not refl.duelMgrAccess then
      xlua.private_accessible(mgr:GetType())
      refl.duelMgrAccess = true
    end
    if enumInt(mgr.serverStatus) ~= RING_REGULAR then return "wait|0|0|" end
    local me = EM.ControllingHeroEntity
    if not (me and me:IsValid()) then return "wait|0|0|" end
    local config = refl.skillConfig or BW.SkillConfigManager.GetElement(ELEMENT_ID)
    if not (config and config.isValid) then return "wait|0|0|" end
    refl.skillConfig = config
    local pool = CS.Lens.Framework.ClassManager
    local damageElemType = refl.damageElemType or typeof(BW.DamageElement)
    refl.damageElemType = damageElemType
    local defaultCollision = refl.defaultCollision or BW.AddElementStruct.DEFAULT.collisionInfo
    refl.defaultCollision = defaultCollision
    local gmVerifyType = CS.Protocal.Cs.SkillVerifyType.SkillVerifyTypeGM
    local TimeUtility = CS.Azur.Gameplay.Core.Misc.TimeUtility
    local alive = BW.EEntityAliveState
    local MFU = CS.Lens.Gameplay.Utility.MyFloatUtility
    local md = me.entity.data
    local formula104 = refl.formula104 or BW.BattleConfigManager.elementFormulaConfig:GetId(104)
    refl.formula104 = formula104

    local ids = mgr:GetEnemyListEnitityId()
    local list = {}
    for i = 0, (ids and ids.Count or 0) - 1 do list[#list + 1] = ids[i] end
    local hits, targets = 0, 0
    for _, id in ipairs(list) do
      local handle = EM.GetEntity(id)
      local d = handle and handle:IsValid() and handle.entity and handle.entity.data
      local hp = d and (tonumber(d.aliveProperty.hp) or 0) or 0
      if d and d.aliveState == alive.Alive and hp > 0 then
        targets = targets + 1
        -- Like the aura: the first hit estimates one hit's damage (formula 104, ignores defence), then
        -- plan half again as many hits as the remaining HP needs, capped by the per-pass setting
        local want = maxHits
        local n = 0
        while n < want do
          n = n + 1
          local element = assert(pool.Get(damageElemType), "no_elem")
          local handedOff = false
          local ok, err = pcall(function()
            element.isRemote = false; element.RemoveWhenSwitchClient = false
            element.uniqueId = 0; element.parentUniqueId = 0
            element:SetExecutor(me, handle, me, nil)
            local verify = CS.CustomBattleVerifyInfo()
            verify.skillVerifyType = gmVerifyType
            verify.opTime = math.floor(TimeUtility.NowMillisecond) + n
            parseElement(element, config, verify, refl)
            element.numberLayers = 1
            element:SetCurrentCollisionInfo(defaultCollision)
            if n == 1 and formula104 then
              local original = element.functionParams
              if original and original.Count > 0 then
                local b = toNumber(MFU, BW.FormulaUtility.Calculate(formula104, element, original, md, d, md))
                if finite(b) and b > 0 then
                  want = math.min(maxHits, math.ceil((hp + 1) / b * 1.5) + 1)
                end
              end
            end
            handedOff = true
            handle.entity:Execute(element)
          end)
          if not handedOff then pool.Free(element) end
          assert(ok, err)
          hits = hits + 1
        end
      end
    end
    return string.format("run|%d|%d|", hits, targets)
  end)
  if okAll then return ret end
  return "error|0|0|" .. tostring(ret or "duel_err"):gsub("[\r\n|]", " ")
end

function S.stop()
  pcall(unlockAll)
  pcall(releaseGuards)
  S.killFlash, S.killColorful, S.keepHp = false, false, false
  S.recent, S.refl = {}, {}
  return "ok"
end

return G("__kibo_aura") and "ok" or "fail"
