
local function G(k) return rawget(_G, k) end
local S = G("__kibo_aura")
if type(S) ~= "table" or S.ver ~= 3 then
  S = {ver = 3, killFlash = false, killColorful = false, recent = {}, refl = {}}
  rawset(_G, "__kibo_aura", S)
end
S.recent = S.recent or {}
S.refl = S.refl or {}

local ELEMENT_ID = 705283724
local RETRY_SECONDS = 0.25
local MAX_BURST_HITS = 24   -- default hits per target per pass (callers may pass 1..64)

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

function S.pass(radius, maxTargets, killFlash, killColorful, maxHits)
  local okAll, ret = pcall(function()
    S.killFlash = (tonumber(killFlash) or 0) == 1
    S.killColorful = (tonumber(killColorful) or 0) == 1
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
        cands[#cands + 1] = {id = id, uuid = tostring(d.UUID),
                             key = tostring(id) .. ":" .. tostring(d.UUID), d2 = d2, hp = hp}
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
            if hpCur.hp <= 0 then break end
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

function S.stop()
  S.killFlash, S.killColorful = false, false
  S.recent, S.refl = {}, {}
  return "ok"
end

return G("__kibo_aura") and "ok" or "fail"
