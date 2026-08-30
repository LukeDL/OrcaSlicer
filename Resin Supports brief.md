# Suportes estilo resina no OrcaSlicer — briefing de implementação

> Coloque este arquivo na raiz do fork do OrcaSlicer. Ele complementa o `AGENTS.md`
> que já existe no repositório (leia aquele primeiro: build, estilo de código, constraints).

## Objetivo

Adicionar um novo **estilo de suporte** ao pipeline FFF do OrcaSlicer que gere
suportes no formato usado por impressoras de resina — pilares finos verticais com
ponta cônica (*pinhead*) de contato mínimo — em vez das paredes/árvores atuais.

Motivação: miniaturas impressas em FDM com suporte estilo resina deixam
cicatrizes muito menores na superfície e são mais fáceis de remover que tree/organic.

## O que este projeto NÃO é

- **Não é** portar o addon Resin2FDM (Painted4Combat). Aquele addon *não gera*
  suportes: ele detecta e engrossa suportes que já vêm no STL pré-suportado.
  Além disso é código fechado (Gumroad/Patreon) e incompatível com a AGPL-3.0 do Orca.
- **Não é** um workaround via objetos separados, modificadores ou 3MF pré-montado.
  A geração tem que acontecer dentro do slicer, no passo `posSupportMaterial`.

## A descoberta central

O OrcaSlicer **já contém o gerador de suportes SLA completo**, herdado do PrusaSlicer,
e ele está compilado (listado em `src/libslic3r/CMakeLists.txt`, linhas ~380-405).
Ele produz exatamente a geometria estilo resina. Não precisamos escrever o algoritmo
do zero — precisamos ligá-lo ao pipeline FFF.

### Arquivos relevantes (verificados no `main`)

| Caminho | Papel |
|---|---|
| `src/libslic3r/SLA/SupportPointGenerator.{cpp,hpp}` | Escolhe onde ficam os pontos de contato, a partir das fatias do objeto. Entrada: `execute(const std::vector<ExPolygons>& slices, ...)` |
| `src/libslic3r/SLA/SupportTreeBuildsteps.{cpp,hpp}` | O algoritmo real: pinhead → pillar → bridge → junction → pedestal, com raycast contra a malha |
| `src/libslic3r/SLA/SupportTreeBuilder.{cpp,hpp}` | Estruturas `Head`, `Pillar`, `Bridge`, `Junction`, `Pedestal`, `DiffBridge` |
| `src/libslic3r/SLA/SupportTreeMesher.{cpp,hpp}` | `pinhead()`, `cylinder()`, `halfcone()`, `sphere()` → `indexed_triangle_set` |
| `src/libslic3r/SLA/SupportTree.hpp` | **API pública** (ver abaixo) |
| `src/libslic3r/SLA/IndexedMesh.{cpp,hpp}` | Malha com AABB tree para os raycasts |

### API pública do gerador SLA

```cpp
// src/libslic3r/SLA/SupportTree.hpp
struct SupportTreeConfig {
    double head_front_radius_mm   = 0.2;   // raio da PONTA (contato com a peça)
    double head_penetration_mm    = 0.5;   // quanto a ponta entra na peça
    double head_back_radius_mm    = 0.5;   // raio da base do pinhead
    double head_width_mm          = 1.0;   // comprimento do cone do pinhead
    double pillar_widening_factor = 0.5;
    double base_radius_mm         = 2.0;
    double base_height_mm         = 1.0;
    double bridge_slope           = M_PI/4;
    double max_bridge_length_mm   = 10.0;
    double object_elevation_mm    = 10;    // ATENÇÃO: no FDM tem que ser 0
    PillarConnectionMode pillar_connection_mode = PillarConnectionMode::dynamic;
    // ...
};

struct SupportableMesh {
    IndexedMesh       emesh;
    SupportPoints     pts;
    SupportTreeConfig cfg;
};

class SupportTree {
    static UPtr create(const SupportableMesh& input, const JobController& ctl = {});
    virtual const indexed_triangle_set& retrieve_mesh(MeshType) const = 0;
};
```

## O ponto de encaixe no pipeline FFF

Já existe precedente exato de "malha 3D → polígonos por camada → suporte FFF":
é o que os suportes *organic* fazem.

Em `src/libslic3r/Support/TreeSupport3D.cpp`, dentro de `organic_draw_branches()`
(a partir da linha ~3673):

```cpp
// ~linha 3866
std::pair<float,float> zspan = extrude_branch(branch.path, config, slicing_params,
                                              move_bounds, branch.has_root, partial_mesh);
// ...monta slice_z por camada...
// ~linha 3880
std::vector<Polygons> slices = slice_mesh(partial_mesh, slice_z, mesh_slicing_params, throw_on_cancel);

// recorta contra colisão e cama:
slices[i] = diff_clipped(slices[i], volumes.getCollision(0, layer_begin + i, true), ApplySafetyOffset::Yes);
slices[i] = intersection(slices[i], volumes.m_bed_area, ApplySafetyOffset::Yes);
remove_small(slices[i], tiny_area);
```

Depois disso os polígonos viram `SupportGeneratorLayers`, e
`src/libslic3r/Support/SupportCommon.cpp` os transforma em extrusões reais.

**Portanto o fluxo alvo é:**

```
fatias do objeto (ExPolygons por camada)
  └─> sla::SupportPointGenerator::execute()      → SupportPoints
        └─> sla::SupportableMesh{ emesh, pts, cfg }
              └─> sla::SupportTree::create()->retrieve_mesh(MeshType::Support)
                    └─> slice_mesh(mesh, slice_z, params)        [igual ao organic]
                          └─> SupportGeneratorLayers
                                └─> SupportCommon.cpp → extrusões  [já existe]
```

## Onde ficam as peças de configuração

- Enum: `src/libslic3r/PrintConfig.hpp:262`
  ```cpp
  enum SupportMaterialStyle {
      smsDefault, smsGrid, smsSnug, smsTreeOrganic, smsTreeSlim, smsTreeStrong, smsTreeHybrid,
  };
  ```
  Adicionar `smsResin` **no fim** (a ordem é serializada em .3mf — nunca inserir no meio).
- Definição/labels: `src/libslic3r/PrintConfig.cpp:6947` (`def = this->add("support_style", coEnum)`).
  Adicionar `enum_values.push_back("resin")` e o label, também no fim.
- Dispatch: `src/libslic3r/PrintObject.cpp:4463`
  ```cpp
  void PrintObject::_generate_support_material()
  {
      if (is_tree(m_config.support_type.value)) { TreeSupport ...; }
      else { PrintObjectSupportMaterial ...; }
  }
  ```
  É aqui que entra o terceiro ramo.
- UI: `src/slic3r/GUI/Tab.cpp` e `ConfigManipulation.cpp` (habilitar/desabilitar campos).

## Plano por marcos

### Marco 1 — protótipo headless (fazer primeiro)
Novo arquivo `src/libslic3r/Support/ResinSupport.{cpp,hpp}`.
Sem UI, sem opções novas: hardcode a config, dispare por variável de ambiente
ou por um `smsResin` temporário. Objetivo único: **ver a geometria aparecer no preview**.

1. Pegar a malha do objeto e as fatias já calculadas (`PrintObject::layers()`, `lslices`).
2. Rodar `SupportPointGenerator`.
3. Montar `SupportableMesh` com `object_elevation_mm = 0`.
4. `SupportTree::create(...)->retrieve_mesh(MeshType::Support)`.
5. Fatiar com `slice_mesh()` e preencher os `SupportGeneratorLayers`,
   copiando a estrutura de `organic_draw_branches`.

Critério de sucesso: fatiar um cubo com overhang e ver pilares no preview.
Não se preocupe com qualidade ainda.

### Marco 2 — clamping para FDM
Sem isso a geometria sai fina demais para o bico extrudar (é o problema exato
que o Resin2FDM resolve manualmente no Blender):

- `head_front_radius_mm` ≥ ~`nozzle_diameter / 2` (0.2 mm num bico 0.4 já é o limite)
- raio do pilar ≥ 2 × largura de extrusão, senão o pilar vira uma linha solta
- `object_elevation_mm = 0` — no SLA a peça fica suspensa acima da plataforma; no FDM não
- Respeitar `support_z_distance` no topo do pinhead (no SLA o contato é colado de propósito;
  `head_penetration_mm` provavelmente precisa virar gap negativo)
- Pilares altos: no SLA a força é de tração para baixo, no FDM o bico empurra
  lateralmente a cada camada. Acima de ~15 mm, trocar cilindro por `halfcone()`
  ou adicionar bridges laterais mais agressivos.

### Marco 3 — opções e UI
Expor `resin_support_tip_diameter`, `resin_support_pillar_diameter`,
`resin_support_max_bridge_length`. Tudo com default que reproduza o comportamento
atual quando o estilo não está selecionado.

### Marco 4 — brim/base dos pilares
`base_radius_mm`/`base_height_mm` do SLA viram pedestais. No FDM provavelmente
é melhor gerar brim de verdade nos pilares que tocam a cama.

## Armadilhas conhecidas

- **Unidades**: o código SLA trabalha em `double` milímetros; o pipeline FFF usa
  `coord_t` escalado (`SCALING_FACTOR`). Toda fronteira precisa de `scaled()`/`unscaled()`.
- **Sistema de coordenadas**: o SLA assume o objeto já transformado e apoiado em Z=0.
  Confira contra `PrintObject::instances()` e o offset da plataforma.
- **TBB**: `organic_draw_branches` roda em `tbb::parallel_for`. Se paralelizar,
  cuidado com estado compartilhado (o `AGENTS.md` alerta sobre isso).
- **Compatibilidade retroativa**: .3mf e perfis são versionados. Um enum novo
  no fim é seguro; reordenar não é.
- **Não regredir o default**: com `smsResin` desligado, zero mudança de comportamento.

## Build no CachyOS

```bash
# uma vez — instala deps do sistema via pacman (existe script específico p/ CachyOS)
./build_linux.sh -u

# primeiro build completo: deps + slicer + AppImage (demorado)
./build_linux.sh -dsi

# a partir daí, só recompilar o slicer:
./build_linux.sh -s

# ou, mais rápido, direto no cmake:
cmake --build build --config RelWithDebInfo --target OrcaSlicer -- -j$(nproc)

# testes
cd build && ctest --output-on-failure
ctest --test-dir ./tests/libslic3r
```

Requisitos checados pelo script: **≥10 GB de RAM disponível** e **≥10 GB de disco livre**
(use `-r` para pular a checagem). Flags úteis: `-e` (RelWithDebInfo), `-b` (Debug),
`-j N` (limitar cores), `-l` (Clang em vez de GCC), `-L` (linker lld — bem mais rápido).

## Impressora alvo do teste

Bambu Lab A1, bico 0.4 mm. Perfis em `resources/profiles/BBL/`.
