
local function G(k) return rawget(_G, k) end
local S = G("__kibo_exp")
if type(S) ~= "table" or S.ver ~= 1 then
  S = {ver = 1, ownedErrs = {}, running = false}
  rawset(_G, "__kibo_exp", S)
end
S.ownedErrs = S.ownedErrs or {}

local TIP_CODES = {
  1004,12035,12036,12041,12042,12043,12045,12046,12047,12060,12061,12062,12065,
  21100,21101,21102,21103,21104,21105,21106,21107,21110,21112,21113,21114,
  21155,21156,21158,21159,21160,21600,21601,21602,21603,21604,21605,21606
}

local function now()
  local ok, v = pcall(function() return tonumber(CS.UnityEngine.Time.realtimeSinceStartup) end)
  return (ok and v) or 0
end

local function setTipFilter(enabled)
  return pcall(function()
    local nd = CS.Azur and CS.Azur.Gameplay and CS.Azur.Gameplay.Core
               and CS.Azur.Gameplay.Core.Net and CS.Azur.Gameplay.Core.Net.NetDefine
    local set = enabled and (nd and nd.NetErrCodeIgnoreSet) or S.errorSet
    if not set then return end
    if enabled then S.errorSet = set end
    for _, code in ipairs(TIP_CODES) do
      if enabled then
        if not set:Contains(code) then
          if set:Add(code) then S.ownedErrs[code] = true end
        end
      elseif S.ownedErrs[code] then
        set:Remove(code)
        S.ownedErrs[code] = nil
      end
    end
    if not enabled then S.errorSet = nil end
  end)
end

local function unlockFog()
  pcall(function()
    local mgr = G("C_MapManager") or (CS.Lens and CS.Lens.Gameplay and CS.Lens.Gameplay.Modules
                and CS.Lens.Gameplay.Modules.Azur and CS.Lens.Gameplay.Modules.Azur.AzurWorld
                and CS.Lens.Gameplay.Modules.Azur.AzurWorld.MapMgr)
    local st = mgr and mgr.GetMapStore and mgr:GetMapStore()
    if st and st.setUnlockAllArea then st:setUnlockAllArea() end
  end)
end

local function getEnumObj(name, num)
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
  if kind == 2 then return E.InteractAttacked or 2 end
  return E.InteractNormal or 0
end

local function getWorldAndMap()
  local W = G("AzurWorld") or (CS.Lens and CS.Lens.Gameplay and CS.Lens.Gameplay.Modules
            and CS.Lens.Gameplay.Modules.Azur and CS.Lens.Gameplay.Modules.Azur.AzurWorld)
  if not W then return nil, nil, 0 end
  local city = W.Instance and tonumber(W.Instance.CurWorldId) or 0
  local map = W.service and W.service.map
  return W, map, city
end

local function getHeroEntity()
  local BW = CS.Lens and CS.Lens.Gameplay and CS.Lens.Gameplay.Modules
             and CS.Lens.Gameplay.Modules.BigWorld
  local EM = BW and BW.EntityManager
  if not EM then return nil end
  local h = EM.ControllingHeroEntity
  if not (h and h:IsValid()) then h = EM.MainPlayer end
  if not (h and h:IsValid() and h.entity and h.entity.data) then return nil end
  return h
end

local function holdHeroAt(world, x, y, z)
  return pcall(function()
    local BW = CS.Lens.Gameplay.Modules.BigWorld
    local h = BW and BW.EntityManager and BW.EntityManager.ControllingHeroEntity
    local dest = CS.UnityEngine.Vector3(x, y, z)
    if not (h and h:IsValid() and h.entity) then error("Controlling hero is not loaded") end
    h.entity:SetPosition(dest, true)
    local ctrl = world and world.playerMgr and world.playerMgr.myPlayerData
                 and world.playerMgr.myPlayerData:GetPlayerMainControl(false)
    if ctrl and ctrl:IsValid() and ctrl.entity and ctrl.entity ~= (h and h.entity) then
      ctrl.entity:SetPosition(dest, true)
    end
    local e = (ctrl and ctrl.entity) or (h and h.entity)
    local tr = e and ((e.transform and e.transform.GetRawTransform and e.transform:GetRawTransform())
                      or (e.GetTransform and e:GetTransform()) or e.transform)
    local cm = G("C_CameraManager")
    if tr and cm and cm.PlayBindTarget then cm.PlayBindTarget(tr, true) end
  end)
end

local BLOCKING_POPUPS = {
  -- Shipped UI configuration identifies the world egg acquisition page by this
  -- exact name; the inventory/incubation pages are separate and stay untouched.
  "pageGetPetEgg", "pageCommonReward", "pageCommonRewardsTip", "pageMiniGameDragonPlate"
}
local JENGA_MAIN, JENGA_PAUSE = "pageDieDieLe", "pageDieDieLePauseTip"
local JENGA_FINISH, JENGA_JOIN = "pageDieDieLeFinish", "pageDieDieLeJoin"
local finishJengaTarget
local function markJengaClosed()
  if S.cur and not S.curFinished then S.jengaClosedTarget = {node=S.cur, epoch=S.epoch} end
end
-- These are C# CSPage names, not Lua page.cls wrappers. The public OnEsc
-- opens the game's pause page; its public options.quitCallback exits the
-- playable. Closing only the main page would leave that playable running.
local function jengaPageState(manager, ui, name)
  local checked, opening, showed = pcall(function()
    if not (manager and manager.IsPageOpeningOrOpened) then return nil end
    local active = manager.IsPageOpeningOrOpened(name)
    if type(active) ~= "boolean" then return nil end
    -- Closing is no longer OpeningOrOpened, but its visible exit animation
    -- must finish before map interactions resume. Do not send it another exit.
    local visible = active
    if not active and manager.IsPageShowed then visible = manager.IsPageShowed(name) end
    return active, visible
  end)
  if checked and type(opening) == "boolean" and type(showed) == "boolean" then
    return opening, showed, true
  end
  if ui and ui.checkPageOpen then
    local ok, value = pcall(ui.checkPageOpen, ui, name)
    if ok and type(value) == "boolean" and (value or checked) then return value, value, true end
  end
  return false, false, false
end
local function closeJenga(t, ui)
  local resolved, manager = pcall(function()
    return CS.Azur and CS.Azur.Gameplay and CS.Azur.Gameplay.UI and CS.Azur.Gameplay.UI.UIManager
  end)
  if not resolved then manager = nil end
  local opened, blocked, allKnown = {}, false, true
  S.jengaPresent = S.jengaPresent or {}
  for _, name in ipairs({JENGA_MAIN, JENGA_PAUSE, JENGA_FINISH, JENGA_JOIN}) do
    local active, visible, known = jengaPageState(manager, ui, name)
    opened[name] = active
    if known then S.jengaPresent[name] = active or visible end
    allKnown = allKnown and known
    -- Missing UI capabilities alone do not block an unopened family. Once a
    -- page was observed, an unknown result cannot prove that it disappeared.
    blocked = blocked or S.jengaPresent[name] == true
  end
  if not blocked then
    -- Native pages/options are pooled. A confirmed closed family ends this
    -- episode, so the same objects can run a later game's normal exit again.
    if allKnown then
      S.jengaQuitSeen, S.jengaExitSent, S.jengaExitError = nil, nil, nil
      S.jengaFinishAt = nil
      for _, name in ipairs({JENGA_MAIN, JENGA_PAUSE, JENGA_FINISH, JENGA_JOIN}) do S.popupCloseAt[name] = nil end
    end
    return false
  end
  -- Keep once-only records across stop/restart while the same native page and
  -- options still exist. Weak keys do not retain pooled game UI objects.
  S.jengaQuitSeen = S.jengaQuitSeen or setmetatable({}, {__mode="k"})
  S.jengaExitSent = S.jengaExitSent or setmetatable({}, {__mode="k"})
  local epoch = S.epoch
  if finishJengaTarget and (S.jengaPresent[JENGA_MAIN] or S.jengaPresent[JENGA_FINISH]) then
    local ok, pending = pcall(finishJengaTarget, t)
    if not ok then return true, tostring(pending) end
    if pending then return true end
  end
  local name = opened[JENGA_PAUSE] and JENGA_PAUSE or
    opened[JENGA_FINISH] and JENGA_FINISH or opened[JENGA_JOIN] and JENGA_JOIN or opened[JENGA_MAIN] and JENGA_MAIN
  if not name then return true, S.jengaExitError end
  if t < (S.popupCloseAt[name] or 0) then return true, S.jengaExitError end
  S.popupCloseAt[name] = t + 0.5
  local ok, err = pcall(function()
    if not (manager and manager.GetPage) then error("小游戏页面接口尚未就绪") end
    local page = manager.GetPage(name)
    if not page then error("小游戏页面尚未就绪") end
    if name == JENGA_PAUSE then
      local options = page.options
      if not options then error("小游戏退出选项尚未就绪") end
      if not S.jengaQuitSeen[options] then
        local callback = options.quitCallback
        if not callback then error("小游戏退出回调尚未就绪") end
        local main = S.jengaPresent[JENGA_MAIN] and manager.GetPage(JENGA_MAIN) or nil
        if S.jengaPresent[JENGA_MAIN] and not main then error("小游戏主页面尚未就绪") end
        S.jengaQuitSeen[options] = true
        if not (main and S.jengaExitSent[main]) then
          if main then S.jengaExitSent[main] = true end
          markJengaClosed()
          -- A callback can throw after dispatching the real exit event. Mark
          -- it before invocation and retry only normal UI closing afterwards.
          local called, detail = pcall(callback)
          if not called then S.jengaExitError = tostring(detail) end
        end
      end
      if not S.running or S.epoch ~= epoch then return end
      if not manager.Close then error("小游戏窗口的关闭接口尚未就绪") end
      if manager.Close(name, nil, nil, false) == false then error("小游戏退出窗口暂时不能关闭") end
    elseif name == JENGA_JOIN then
      -- Join.OnClose performs the game's cancel callback when not submitted.
      -- Do not submit/start a new game just to dismiss its entry page.
      if not manager.Close then error("小游戏窗口的关闭接口尚未就绪") end
      markJengaClosed()
      if manager.Close(name, nil, nil, false) == false then error("小游戏开始窗口暂时不能关闭") end
    elseif name == JENGA_FINISH or not S.jengaExitSent[page] then
      if not page.OnEsc then error("小游戏正常退出接口尚未就绪") end
      if name == JENGA_FINISH then markJengaClosed() end
      page:OnEsc()
    end
  end)
  if not ok then return true, tostring(err) end
  return true, S.jengaExitError
end
local function closeBlockingPopups(t)
  local ui = G("L_UI")
  local blocked, detail, epoch = false, nil, S.epoch
  S.popupCloseAt = S.popupCloseAt or {}
  for _, name in ipairs((ui and ui.checkPageOpen) and BLOCKING_POPUPS or {}) do
    local checked, opened = pcall(ui.checkPageOpen, ui, name)
    if checked and opened == true then
      blocked = true
      if t >= (S.popupCloseAt[name] or 0) then
        S.popupCloseAt[name] = t + 0.5
        local ok, err = pcall(function()
          if name == "pageMiniGameDragonPlate" and ui.getPage then
            local page = ui:getPage(name)
            local cls = page and page.cls
            if cls and cls.closeDragonPlate then return cls:closeDragonPlate() end
          end
          if not ui.close then error("获得窗口的关闭接口尚未就绪") end
          if ui:close(name) == false then error("获得窗口暂时不能关闭") end
        end)
        if not ok then detail = tostring(err) end
        if not S.running or S.epoch ~= epoch then return true end
      end
    else
      S.popupCloseAt[name] = nil
    end
  end
  local jenga, jengaError = closeJenga(t, ui)
  return blocked or jenga, jengaError or detail, jenga
end

local lastHealAt = 0
local function combatGuard(radius)
  local r = tonumber(radius) or 40
  local killed = 0
  -- 1. 残血/阵亡自动随身星脉恢复
  pcall(function()
    local sh = G("L_StarHealingStore")
    if not (sh and sh.req_CSProtoWorldMapActiveBehavior) then return end
    local tNow = now()
    if tNow - lastHealAt < 4.0 then return end
    local BW = CS.Lens.Gameplay.Modules.BigWorld
    local EM = BW and BW.EntityManager
    local h = getHeroEntity()
    if not (EM and h) then return end
    local d = h.entity.data
    local needHeal = EM.IsEntityDead(tonumber(d.entityId) or 0) == true
    if not needHeal and d.aliveProperty then
      local MFU = CS.Lens.Gameplay.Utility and CS.Lens.Gameplay.Utility.MyFloatUtility
      local function fnum(v)
        if type(v) == "number" then return v end
        if MFU and MFU.GetFloat then
          local ok, res = pcall(MFU.GetFloat, v)
          if ok and type(res) == "number" then return res end
        end
        return tonumber(v) or 0
      end
      local hp = fnum(d.aliveProperty.hp)
      local mhp = fnum(d.aliveProperty.TotalHp)
      if mhp > 0 and (hp / mhp) < 0.38 then needHeal = true end
    end
    if needHeal then
      lastHealAt = tNow
      sh:req_CSProtoWorldMapActiveBehavior()
    end
  end)
  -- 2. 清剿附近镇守怪（保护闪光/异色奇波）+ 强制脱战解除交互锁
  pcall(function()
    local aura = G("__kibo_aura")
    if aura and aura.pass then
      local res = aura.pass(r, 0, 0, 0)
      if type(res) == "string" then
        local h1, d1 = res:match("^(%d+)|(%d+)")
        killed = (tonumber(h1) or 0) + (tonumber(d1) or 0)
      end
    end
    if killed > 0 then
      local BW = CS.Lens.Gameplay.Modules.BigWorld
      local bm = BW and BW.BattleManager
      if bm and bm.ForceOutBattle then bm.ForceOutBattle(function() end) end
    end
  end)
  return killed
end

local PHASE1_TYPES = {
  {num=24,  name="STP",                    label="星脉主传送点"},
  {num=21,  name="TransferPointSmall",     label="传送锚点"},
  {num=22,  name="TransferPointSecondary", label="区域传送点"},
  {num=301, name="SuYaDungeonEntry",       label="秘境入口"},
  {num=303, name="DungeonTransfer",        label="副本传送门"},
}
local CHEST_TYPES = {
  {num=35, name="ChestGold",     label="黄金宝箱"},
  {num=33, name="ChestSilver",   label="白银宝箱"},
  {num=34, name="ChestIron",     label="铁宝箱"},
  {num=32, name="ChestWooden",   label="木宝箱"},
  {num=30, name="Chest",         label="宝箱"},
  {num=52, name="ChestEnemies",  label="镇守宝箱"},
  {num=11, name="TreasureChest", label="宝箱"},
}
local OCULUS_TYPES = {
  {num=37,  name="Oculus",  label="星瞳"},
  {num=163, name="Wumi",    label="呜咪"},
  {num=31,  name="KiboEgg", label="奇波蛋"},
}
local PUZZLE_TYPES = {
  {num=101, name="Playable",              label="探索玩法", playable=true},
  {num=18,  name="PuzzleChestItem",       label="解谜宝箱"},
  {num=13,  name="PuzzleItem",            label="解谜机关"},
  {num=161, name="PetPuzzleAttrItem",     label="属性解谜"},
  {num=162, name="PetPuzzleTalkItem",     label="对话解谜"},
  {num=164, name="GuideNavigator",        label="引路星灵"},
  {num=102, name="EMP",                   label="电磁机关"},
  {num=130, name="BounceItem",            label="弹跳机关"},
  {num=36,  name="PlayableBreakableItem", label="解谜破坏物", attack=true},
  {num=14,  name="RepairItem",            label="修复机关"},
  {num=19,  name="RepairVehicleItem",     label="修复载具"},
  {num=304, name="DungeonRewardPoint",    label="秘境领奖台"},
}

local function scanTypesToRoute(map, city, types, isTp, originX, originY, originZ, phaseNum, outRoute, seenIds)
  local tableApi = G("C_TDWorldmapTable") or (CS.Azur and CS.Azur.Gameplay and CS.Azur.Gameplay.Table
                   and CS.Azur.Gameplay.Table.TDWorldmapTable)
  local spTbl = CS.Azur and CS.Azur.Gameplay and CS.Azur.Gameplay.Table
                and CS.Azur.Gameplay.Table.TDWorldSpawnerTable
  if not (tableApi and tableApi.GetData) then
    return originX, originY, originZ, false, "World map table is unavailable"
  end
  local sceneStore = G("L_SceneStore")
  local cands, ready, scanError = {}, true, nil
  for _, spec in ipairs(types) do
    local ok, err = pcall(function()
      local ids = map:GetObjectsIdByType(city, getEnumObj(spec.name, spec.num))
      -- Azur JP change: the JP client returns nil (not an empty list) for an object type the
      -- current map has none of. tick() only scans a prepared map, so nil means "none here";
      -- treating it as "not ready" kept the end-of-route rescan from ever finishing.
      if not ids then return end
      for i = 0, (tonumber(ids.Count) or 0) - 1 do
        local id = tonumber(ids[i])
        if id and id > 0 and not seenIds[id] then
          local done = map:IsObjectComplete(id) == true
          if not done and map.GetServerData then
            local data = map:GetServerData(id)
            done = data and data.complete == true
          end
          if not done and isTp and sceneStore and sceneStore.getPointIsUnlock then
            done = sceneStore:getPointIsUnlock(id) == true
          end
          if done then
            seenIds[id] = true
          else
            local row = tableApi.GetData(id, city)
            local pos = row and row.Position
            if not pos then
              -- Streaming rows must remain eligible for the next scan.
              ready = false
            else
              local x, y, z = tonumber(pos.x), tonumber(pos.y), tonumber(pos.z)
              if x and y and z and math.abs(x) < 20000 and math.abs(z) < 20000 and y > -500 and y < 3000 then
                local name = spec.label
                pcall(function()
                  if spTbl and row.spawnerId then
                    local sp = spTbl.GetData(tonumber(row.spawnerId) or 0)
                    if sp and sp.name then
                      local label = tostring(sp.name.value or sp.name)
                      if #label > 0 then name = label end
                    end
                  end
                end)
                cands[#cands + 1] = {id=id, phase=phaseNum, name=name, x=x, y=y, z=z,
                  playable=spec.playable == true, attack=spec.attack == true,
                  isOculus=spec.num == 37, isTp=isTp, typeName=spec.name, typeNum=spec.num}
                seenIds[id] = true
              else
                error("Invalid world map position for target " .. tostring(id))
              end
            end
          end
        end
      end
    end)
    if not ok then ready = false; scanError = tostring(err) end
  end
  local used, cx, cy, cz = {}, originX, originY, originZ
  for _ = 1, #cands do
    local best, distance
    for i, node in ipairs(cands) do
      if not used[i] then
        local d = (node.x-cx)^2 + (node.y-cy)^2 + (node.z-cz)^2
        if not distance or d < distance then best, distance = i, d end
      end
    end
    if not best then break end
    local node = cands[best]; used[best] = true
    outRoute[#outRoute + 1] = node
    cx, cy, cz = node.x, node.y, node.z
  end
  return cx, cy, cz, ready, scanError
end

local function collectNearbyPlayables(world, targetId, cx, cy, cz, radius)
  local list = {}
  pcall(function()
    local helper = CS.Lens.Gameplay.Modules.Azur.PlayableUnitHelper
    local pmgr = world and world.PlayableUnitMgr
    if not (helper and pmgr and pmgr.PlayableUnits) then return end
    local r2 = (radius or 26)^2
    local e = pmgr.PlayableUnits:GetEnumerator()
    while e:MoveNext() do
      if #list >= 3 then break end
      local unit = e.Current and e.Current.Value
      if unit then
        local uid = tonumber(unit.id) or 0
        local wid = tonumber(unit.worldmapId) or 0
        local match = (targetId and wid > 0 and wid == targetId) or (unit.isRunning == true)
        if not match then
          local okP, up = pcall(function() return unit.Pos end)
          if okP and up then
            local d2 = (tonumber(up.x) - cx)^2 + (tonumber(up.y) - cy)^2 + (tonumber(up.z) - cz)^2
            if d2 <= r2 then match = true end
          end
        end
        if match and uid > 0 and not (S.jengaSkippedTargets and S.jengaSkippedTargets[wid]) then
          local okFin, isFin = pcall(function() return helper.IsFinish(unit) or unit.stateComplete == true end)
          local okClaimed, allClaimed = pcall(function() return helper.IsAllRewardClaimed(unit) end)
          if not (okFin and isFin and okClaimed and allClaimed) then
            list[#list + 1] = unit
          end
        end
      end
    end
  end)
  return list
end

local function sweepUnlockedChests(map, city, cx, cy, cz, radius)
  pcall(function()
    local tableApi = G("C_TDWorldmapTable") or CS.Azur.Gameplay.Table.TDWorldmapTable
    local itNormal = getInteractEnum(0)
    if not (map and tableApi and tableApi.GetData) then return end
    local r2 = (radius or 24)^2
    local opened = 0
    local types = {
      getEnumObj("TreasureChest", 11), getEnumObj("PuzzleChestItem", 18),
      getEnumObj("Chest", 30), getEnumObj("ChestWooden", 32),
      getEnumObj("ChestSilver", 33), getEnumObj("ChestIron", 34),
      getEnumObj("ChestGold", 35)
    }
    for _, otype in ipairs(types) do
      if opened >= 3 then return end
      local okIds, ids = pcall(function() return map:GetObjectsIdByType(city, otype) end)
      if okIds and ids then
        for i = 0, (tonumber(ids.Count) or 0) - 1 do
          if opened >= 3 then return end
          local id = tonumber(ids[i])
          if id and id > 0 and map:IsObjectActive(id) and not map:IsObjectComplete(id) then
            local sd = map:GetServerData(id)
            if not (sd and sd.complete == true) then
              local okR, row = pcall(function() return tableApi.GetData(id, city) end)
              local p = okR and row and row.Position
              if p then
                local d2 = (tonumber(p.x) - cx)^2 + (tonumber(p.y) - cy)^2 + (tonumber(p.z) - cz)^2
                if d2 <= r2 then
                  pcall(function() map:TryInteractObject(id, 0, false, itNormal, false, function() end, 0, 0, nil, 0, 0) end)
                  opened = opened + 1
                end
              end
            end
          end
        end
      end
    end
  end)
end

-- Native completion glue: RVA 0x80820, GetExploreInfo replaces the private
-- m_exploreInfo dictionary walk; no game field offsets are carried into Lua.
local function claimExploreReward(city)
  if city <= 0 or city == 701 then return true end
  local t = now()
  if S.lastClaimTime and t - S.lastClaimTime < 10 then return true end
  return pcall(function()
    local store = CS.Lens.Gameplay.UI.worldExplore.WorldExploreStore.GetStore()
    if not store then error("WorldExploreStore unavailable") end
    local info = store:GetExploreInfo(city)
    if not info then return end
    local level = tonumber(info.lv) or 0
    local claimed = info.rewards and tonumber(info.rewards.Count) or 0
    if level <= 0 or claimed >= level then return end
    store:ReqWorldExploreReward(city, nil)
    S.lastClaimTime = t
  end)
end

-- RVA 0x858B0: one enabled nearby book/voice interaction per visited point,
-- with a run-owned SID ledger. The original call at 0x84319 uses 22 metres.
local function collectNearbyBook(world, hero)
  return pcall(function()
    local mgr = world.InteractMgr
    if not mgr then error("WorldInteractManager unavailable") end
    local wi = CS.Azur.Gameplay.World.WorldInteract
    local kinds = wi.InteractType
    if kinds.pickUpBook == nil or kinds.FoundVoiceOnce == nil then
      error("Book interaction types unavailable")
    end
    local list = mgr:GetAllWorldInteracts(nil)
    if not list then error("World interaction list unavailable") end
    local origin = hero.entity.data:GetPosition()
    local reason = wi.WorldInteractActionInvoker.InteractReason.__CastFrom(1)
    for i = 0, (tonumber(list.Count) or 0) - 1 do
      local item = list[i]
      if item and item.IsEnabled == true and item.CanTrigger == true then
        local sid = tonumber(item:GetSID()) or 0
        if sid <= 0 or not S.booksSeen[sid] then
          local kind = item:GetInteractType()
          local eligible = kind == kinds.pickUpBook
          if kind == kinds.FoundVoiceOnce then
            local action = item:GetAction()
            if action then
              -- FoundVoiceOnceAction.m_Played is Boolean in both metadata dumps.
              -- 36 = BindingFlags.Instance | BindingFlags.NonPublic.
              local field = action:GetType():GetField("m_Played", 36)
              if not field or field.FieldType.FullName ~= "System.Boolean" then
                error("FoundVoiceOnceAction.m_Played unavailable")
              end
              eligible = field:GetValue(action) == false
            end
          end
          if eligible then
            local pos = item:GetWorldPosition()
            local dx, dy, dz = pos.x-origin.x, pos.y-origin.y, pos.z-origin.z
            if dx*dx + dy*dy + dz*dz <= 22*22 then
              item:TriggerInteractEvt(reason)
              if sid > 0 then S.booksSeen[sid] = true end
              return
            end
          end
        end
      end
    end
  end)
end

local function operationError(err)
  return "err|0|0|0|0|" .. tostring(err):gsub("[|\r\n]", " ")
end

local function status(detail)
  return string.format("run|%d|%d|%d|%d|%s", S.phase or 0, S.done or 0,
    S.skipped or 0, S.total or 0, tostring(detail or S.targetName or ""):gsub("[|\r\n]", " "))
end

local function pauseTimers(t)
  if not S.pauseSince then S.pauseSince = t end
end

local function resumeTimers(t)
  if not S.pauseSince then return end
  local elapsed = math.max(t - S.pauseSince, 0)
  for _, field in ipairs({"t0", "tHold", "tWait", "nodeDeadline", "nextInteract", "nextScan", "quietSince"}) do
    if type(S[field]) == "number" then S[field] = S[field] + elapsed end
  end
  S.pauseSince = nil
end

function S.stop()
  S.epoch = (S.epoch or 0) + 1
  S.running = false
  S.cur, S.units, S.route, S.knownIds = nil, {}, {}, {}
  S.booksSeen, S.booksCheckedNode = {}, nil
  S.doBooks, S.autoClaim = false, false
  S.state, S.pauseSince, S.retryAt = "idle", nil, nil
  S.otherCity, S.otherCitySince, S.callbackError = nil, nil, nil
  S.popupCloseAt = {}
  S.jengaExitError = nil
  S.jengaClosedTarget, S.jengaFinishAt = nil, nil
  S.jengaSkippedTargets = nil
  local ok, err = setTipFilter(false)
  return ok and "ok" or ("ERR|" .. tostring(err):gsub("[|\r\n]", " "))
end

local function appendRoute(map, city, origin)
  local cx, cy, cz = tonumber(origin.x) or 0, tonumber(origin.y) or 0, tonumber(origin.z) or 0
  local ready, scanError, before = true, nil, #S.route
  local function scan(types, waypoint, phase)
    local valid, err
    cx, cy, cz, valid, err = scanTypesToRoute(map, city, types, waypoint, cx, cy, cz,
      phase, S.route, S.knownIds)
    if not valid then ready = false end
    if err then scanError = err end
  end
  if S.options.waypoints then scan(PHASE1_TYPES, true, 1) end
  if S.options.mode ~= 1 then
    local types = {}
    if S.options.chests then for _, v in ipairs(CHEST_TYPES) do types[#types+1] = v end end
    if S.options.oculus then for _, v in ipairs(OCULUS_TYPES) do types[#types+1] = v end end
    if #types > 0 then scan(types, false, 2) end
    if S.options.puzzles then scan(PUZZLE_TYPES, false, 3) end
  end
  S.total = #S.route
  return #S.route-before, ready, scanError
end

local function mapPrepared(map)
  local ok, prepared = pcall(function() return map.IsScenePrepared end)
  return not ok or prepared ~= false
end

local function start(mode, doWp, doOcu, doChest, doPuz, stepDelay, doBooks, autoClaim)
  local stopped = S.stop()
  if stopped ~= "ok" then return operationError(stopped) end
  local world, map, city = getWorldAndMap()
  if not (world and city > 0 and city ~= 701) then return "err|scene" end
  S.running, S.city = true, city
  S.options = {mode=mode, waypoints=doWp == 1 or mode == 1, oculus=doOcu == 1,
    chests=doChest == 1, puzzles=doPuz == 1}
  S.doBooks, S.autoClaim = mode ~= 1 and doBooks == 1, mode ~= 1 and autoClaim == 1
  S.idx, S.done, S.skipped, S.total, S.phase = 0, 0, 0, 0, 0
  S.errorRetries, S.lastError, S.waitReason = 0, nil, nil
  S.stepDelay = math.max(0.35, math.min(tonumber(stepDelay) or 0.5, 2.5))
  S.state, S.nextScan, S.quietSince, S.emptyScans = "pick", now(), nil, 0
  S.targetName = "Scanning current map"
  unlockFog()
  local ok, err = setTipFilter(true)
  if not ok then error(err) end
  local initialized, initError = pcall(function()
    local hero = getHeroEntity()
    if map and mapPrepared(map) and hero then
      local origin = hero.entity.data:GetPosition()
      if origin then
        local _, _, scanError = appendRoute(map, city, origin)
        if scanError then S.lastError = scanError end
      end
    end
  end)
  if not initialized then S.lastError = tostring(initError) end
  if S.route[1] then S.phase, S.targetName = S.route[1].phase, S.route[1].name end
  -- An empty initial stream is not a completed map. The scheduled scan remains
  -- active until several successful scans agree that no new targets exist.
  return string.format("ok|%d|%d", S.total, city)
end

function S.start(...)
  local ok, result = pcall(start, ...)
  if ok then return result end
  S.lastError = tostring(result)
  S.stop()
  return operationError(result)
end

local function completed(map, node)
  if S.cur == node and S.units and #S.units > 0 then
    local helper = CS.Lens.Gameplay.Modules.Azur.PlayableUnitHelper
    if not helper then return false end
    for _, unit in ipairs(S.units) do
      if not helper.IsFinish(unit) or not unit.stateComplete or not helper.IsAllRewardClaimed(unit) then return false end
    end
    return true
  end
  if map:IsObjectComplete(node.id) == true then return true end
  if map.GetServerData then
    local data = map:GetServerData(node.id)
    if data and data.complete == true then return true end
  end
  local store = G("L_SceneStore")
  return node.isTp and store and store.getPointIsUnlock and store:getPointIsUnlock(node.id) == true or false
end

-- Azur change: the route is planned once per scan, so a target can be collected, despawned or
-- streamed out before its turn. Confirm it is still listed on the map before teleporting to it.
-- A failed query is not evidence of absence; the normal completion checks then decide.
local function stillPresent(map, city, node)
  local ok, present = pcall(function()
    local ids = map:GetObjectsIdByType(city, getEnumObj(node.typeName, node.typeNum))
    if not ids then return false end
    for i = 0, (tonumber(ids.Count) or 0) - 1 do
      if tonumber(ids[i]) == node.id then return true end
    end
    return false
  end)
  return not ok or present
end

local function finishNode(success, t, reason)
  if success then S.done = S.done + 1; S.lastError = nil
  else S.skipped = S.skipped + 1; S.lastError = reason or "Target did not complete" end
  S.curFinished = true
  S.requestSeq = (S.requestSeq or 0) + 1
  S.state, S.tWait = "cool", t + S.stepDelay
end

local function requestNode(world, map, node, t)
  S.nodeAttempts = S.nodeAttempts + 1
  S.nextInteract = t + 1.0
  S.state = "await"
  S.requestSeq = (S.requestSeq or 0) + 1
  local epoch, sequence = S.epoch, S.requestSeq
  if node.attack then
    local net = G("L_Net")
    if not (net and CS.ProtoHelper) then error("Breakable interaction API is unavailable") end
    local pos = CS.ProtoHelper.ToServerPos(CS.UnityEngine.Vector3(node.x, node.y, node.z))
    net:sendMessage(9133, {objs={{obj={obj_id=node.id, state_data={step=1, complete=false, cur_hp=0}},
      pos={x=tonumber(pos.x),y=tonumber(pos.y),z=tonumber(pos.z)},
      interact_type=2,tool_type=0,tool_cfg_id=0}}}, function(_, code)
        if not (S.running and S.epoch == epoch and S.requestSeq == sequence and S.cur == node and not S.curFinished) then return end
        local ok, err = pcall(function()
          local current, currentMap, city = getWorldAndMap()
          if not (current and currentMap == map and city == S.city) then return end
          if tonumber(code) ~= 0 then error("Breakable request rejected: " .. tostring(code)) end
          map:TryInteractObject(node.id,0,false,getInteractEnum(2),false,function() end,0,0,nil,0,0)
        end)
        if not ok then S.callbackError = tostring(err) end
      end, nil, {isMask=false})
  else
    local accepted = map:TryInteractObject(node.id,0,false,getInteractEnum(0),false,function() end,0,0,nil,0,0)
    if accepted == false then error("Map interaction was rejected") end
  end
end

local function drivePlayable(t)
  local helper = CS.Lens.Gameplay.Modules.Azur.PlayableUnitHelper
  if not helper then error("Playable helper is unavailable") end
  local acted = false
  for _, unit in ipairs(S.units) do
    if unit.initialized == true then
      if not helper.IsFinish(unit) then
        if not unit.isRunning then helper.TryStartPlayable(unit, nil)
        else helper.SetPlayableUnitFinish(unit, 0, nil, 9999) end
        acted = true
      elseif not unit.stateComplete then
        helper.SetPlayableUnitComplete(unit, 0, nil); acted = true
      elseif helper.CanClaimAllReward(unit) and not helper.IsAllRewardClaimed(unit) then
        helper.ClaimPlayableFinishRewards(unit, nil, -1, nil); acted = true
      end
    end
  end
  if acted then S.nodeAttempts = S.nodeAttempts + 1 end
  S.nextInteract = t + 0.75
end

finishJengaTarget = function(t)
  if S.state ~= "puzzle" or not S.cur or S.curFinished then return false end
  local closed = S.jengaClosedTarget
  if closed and closed.epoch == S.epoch and closed.node == S.cur then return false end
  local target
  for _, unit in ipairs(S.units or {}) do
    -- Nearby unrelated playables are not evidence that they own this UI.
    if tonumber(unit.worldmapId) == S.cur.id then target = unit; break end
  end
  if not target or (S.nodeAttempts or 0) >= 8 then return false end
  if t < (S.jengaFinishAt or 0) then return true end
  S.jengaFinishAt = t + 0.75
  S.nodeAttempts = (S.nodeAttempts or 0) + 1
  local helper = CS.Lens.Gameplay.Modules.Azur.PlayableUnitHelper
  if not helper then error("Playable helper is unavailable") end
  if target.initialized ~= true then return false end
  if not helper.IsFinish(target) then
    if target.isRunning ~= true then return false end
    helper.SetPlayableUnitFinish(target, 0, nil, 9999)
  elseif not target.stateComplete then
    helper.SetPlayableUnitComplete(target, 0, nil)
  elseif not helper.IsAllRewardClaimed(target) then
    if helper.CanClaimAllReward(target) then helper.ClaimPlayableFinishRewards(target, nil, -1, nil) end
  else
    return false
  end
  -- This path never starts/restarts a game while its UI owns input. Once the
  -- existing completion budget is exhausted, normal quit remains available.
  return true
end

local function tick(t)
  local world, map, city = getWorldAndMap()
  if city and city > 0 and city ~= S.city then
    pauseTimers(t)
    if S.otherCity ~= city then S.otherCity, S.otherCitySince = city, t end
    if t - S.otherCitySince >= 1.0 then S.stop(); return "scene|0|0|0|0|" end
    return status("Waiting for world transition")
  end
  S.otherCity, S.otherCitySince = nil, nil
  -- Reward pages can hide the hero or suspend map preparation. Handle them
  -- before those readiness checks, including cooldown/await and the route tail.
  local epoch = S.epoch
  local popup, popupError, jenga = closeBlockingPopups(t)
  if S.epoch ~= epoch or not S.running then return S.running and status() or "idle|0|0|0|0|" end
  if popup then
    pauseTimers(t)
    S.waitReason = jenga and (popupError and "正在等待小游戏正常退出" or "等待小游戏退出") or
      (popupError and "正在重试关闭获得窗口" or "等待获得窗口关闭")
    return status(S.waitReason)
  end
  if not (world and map and city == S.city) or not mapPrepared(map) then
    pauseTimers(t); S.waitReason = "Waiting for map loading"; return status(S.waitReason)
  end
  local hero = getHeroEntity()
  if not hero then pauseTimers(t); S.waitReason = "Waiting for controlling hero"; return status(S.waitReason) end
  resumeTimers(t)
  S.waitReason = nil
  if S.callbackError then local err = S.callbackError; S.callbackError = nil; error(err) end

  if S.state == "cool" then
    if S.doBooks and S.booksCheckedNode ~= S.idx then
      local ok, err = collectNearbyBook(world, hero)
      if not ok then error(err) end
      S.booksCheckedNode = S.idx
    end
    if t < S.tWait then return status() end
    S.state, S.cur, S.units = "pick", nil, {}
  end

  if S.state == "pick" then
    while true do
      if S.idx >= #S.route then
        if t < S.nextScan then return status("Checking for newly loaded targets") end
        S.nextScan = t + 0.75
        local origin = hero.entity.data:GetPosition()
        if not origin then error("Hero position is unavailable") end
        local added, ready, err = appendRoute(map, city, origin)
        if err then error(err) end
        if added > 0 then S.quietSince, S.emptyScans = nil, 0
        elseif not ready then S.quietSince, S.emptyScans = nil, 0; return status("Waiting for map data")
        else
          S.quietSince = S.quietSince or t; S.emptyScans = S.emptyScans + 1
          if S.emptyScans >= 3 and t - S.quietSince >= 2.0 then
            if S.autoClaim then local ok, claimError = claimExploreReward(city); if not ok then error(claimError) end end
            local done, skipped, total = S.done, S.skipped, S.total
            S.stop(); return string.format("done|4|%d|%d|%d|", done, skipped, total)
          end
          return status("Checking for newly loaded targets")
        end
      end
      local index, node = S.idx + 1, S.route[S.idx + 1]
      if completed(map, node) then S.idx = index; S.done = S.done + 1
      elseif not stillPresent(map, city, node) then S.idx = index; S.skipped = S.skipped + 1
      else
        local dx = node.isOculus and node.x or node.x + 0.8
        local dy = node.isOculus and node.y or node.y + 0.5
        local dz = node.isOculus and node.z or node.z + 0.8
        local ok, err = holdHeroAt(world, dx, dy, dz)
        if not ok then error(err) end
        S.idx, S.cur, S.curFinished, S.units = index, node, false, {}
        S.phase, S.targetName, S.state = node.phase, node.name, "poll"
        S.dx, S.dy, S.dz, S.t0, S.tHold = dx, dy, dz, t, t
        S.nodeAttempts, S.nextInteract = 0, t
        S.nodeDeadline = t + (node.phase == 3 and 12 or 8)
        return status()
      end
    end
  end

  local node = S.cur
  if not node then S.state = "pick"; return status() end
  local closed = S.jengaClosedTarget
  if closed and closed.epoch == S.epoch and closed.node == node then S.jengaClosedTarget = nil
  else closed = nil end
  if completed(map, node) then
    if node.phase == 3 then combatGuard(40); sweepUnlockedChests(map, city, node.x, node.y, node.z, 24) end
    finishNode(true, t); return status()
  end
  if closed then
    -- A failed/abandoned playable can remain in the manager as running while
    -- its async state settles. Do not collect it again for a subsequent node.
    S.jengaSkippedTargets = S.jengaSkippedTargets or {}
    S.jengaSkippedTargets[node.id] = true
    finishNode(false, t, "已退出未完成的小游戏")
    return status(S.lastError)
  end
  if t >= S.nodeDeadline then
    finishNode(false, t, S.lastError or "Target did not complete after bounded retries")
    return status(S.lastError)
  end
  if t - S.tHold >= 0.18 then
    local ok, err = holdHeroAt(world, S.dx, S.dy, S.dz)
    if not ok then error(err) end
    S.tHold = t
  end
  if S.state == "poll" then
    if t - S.t0 < 0.45 then return status() end
    local active = map:IsObjectActive(node.id) == true
    if not active and not node.playable then return status("Waiting for target streaming") end
    combatGuard(40)
    if node.phase == 3 then
      local units = collectNearbyPlayables(world, node.id, node.x, node.y, node.z, 26)
      if #units > 0 then S.units, S.state = units, "puzzle"
      elseif node.playable then return status("Waiting for playable loading")
      else requestNode(world, map, node, t) end
    else requestNode(world, map, node, t) end
  elseif S.state == "await" then
    if t >= S.nextInteract and S.nodeAttempts < 3 and map:IsObjectActive(node.id) == true then requestNode(world, map, node, t) end
  end
  if S.state == "puzzle" and t >= S.nextInteract and S.nodeAttempts < 8 then drivePlayable(t) end
  if completed(map, node) then
    if node.phase == 3 then combatGuard(40); sweepUnlockedChests(map, city, node.x, node.y, node.z, 24) end
    finishNode(true, t)
  end
  return status()
end

function S.tick()
  if not S.running then return "idle|0|0|0|0|" end
  local t = now()
  if S.retryAt and t < S.retryAt then return status("Retrying exploration: " .. tostring(S.lastError)) end
  local ok, result = pcall(tick, t)
  if ok then S.errorRetries, S.retryAt = 0, nil; return result end
  S.lastError = tostring(result):gsub("[|\r\n]", " ")
  S.errorRetries = (S.errorRetries or 0) + 1
  if S.errorRetries >= 5 then
    local err = S.lastError
    S.stop()
    return operationError(err)
  end
  pauseTimers(t)
  S.retryAt = t + math.min(0.5 * 2^(S.errorRetries - 1), 3)
  return status("Retrying exploration: " .. S.lastError)
end
