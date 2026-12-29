using System.Data;
using System.Globalization;
using System.Security.Cryptography;
using System.Text;
using System.Text.RegularExpressions;
using Microsoft.Extensions.FileProviders;
using MySqlConnector;

var builder = WebApplication.CreateBuilder(args);

// Explicitly bind to 0.0.0.0:5180 so Windows PC and Galaxy phone (via Tailscale/LAN) can reach the API/PWA
builder.WebHost.UseUrls("http://0.0.0.0:5180");

builder.Services.AddCors(options =>
{
    options.AddDefaultPolicy(policy =>
        policy.AllowAnyOrigin().AllowAnyHeader().AllowAnyMethod());
});

var app = builder.Build();

const decimal AvgSupplyCostPerSale = 1.50m;

app.UseCors();
app.UseDefaultFiles();
app.UseStaticFiles();

// Serve SKU photos from D:\AiResellerData\sku_images\ at /uploads/skus/...
var skuImagesDir = builder.Configuration["AiReseller:SkuImagesDir"] ?? @"D:\AiResellerData\sku_images";
try
{
    Directory.CreateDirectory(skuImagesDir);
}
catch
{
    // Safe fallback if running in non-Windows environment
}

if (Directory.Exists(skuImagesDir))
{
    app.UseStaticFiles(new StaticFileOptions
    {
        FileProvider = new PhysicalFileProvider(skuImagesDir),
        RequestPath = "/uploads/skus"
    });
}

string GetConnStr() =>
    builder.Configuration.GetConnectionString("AiDb")
    ?? throw new InvalidOperationException("Missing ConnectionStrings:AiDb in configuration / user secrets.");

// ---------------------------------------------------------------------------
// Health
// ---------------------------------------------------------------------------
app.MapGet("/api/health", async () =>
{
    try
    {
        await using var conn = new MySqlConnection(GetConnStr());
        await conn.OpenAsync();
        await using var cmd = new MySqlCommand("SELECT 1;", conn);
        await cmd.ExecuteScalarAsync();
        return Results.Ok(new { ok = true, status = "healthy", time = DateTime.UtcNow });
    }
    catch (Exception ex)
    {
        return Results.Problem($"Database health check failed: {ex.Message}");
    }
});

// ---------------------------------------------------------------------------
// SKUs (summary badge, GET, POST, PUT, DELETE, Photo Upload/Delete, Merge)
// ---------------------------------------------------------------------------
app.MapGet("/api/skus/summary", async () =>
{
    await using var conn = new MySqlConnection(GetConnStr());
    await conn.OpenAsync();

    await using var cmd = new MySqlCommand(@"
SELECT
    COUNT(*) AS total,
    SUM(CASE WHEN on_hand < 0 THEN 1 ELSE 0 END) AS neg_count,
    SUM(CASE WHEN on_hand < 0 AND lot_count > 0 THEN 1 ELSE 0 END) AS neg_existing_count,
    SUM(CASE WHEN on_hand < 0 AND lot_count = 0 THEN 1 ELSE 0 END) AS neg_new_count
FROM (
    SELECT
        s.sku_id,
        COALESCE((SELECT SUM(m.qty_delta) FROM inventory_movements m WHERE m.sku_id = s.sku_id), 0) AS on_hand,
        (SELECT COUNT(*) FROM inventory_lots l WHERE l.sku_id = s.sku_id) AS lot_count
    FROM internal_skus s
) t;", conn);

    await using var rdr = await cmd.ExecuteReaderAsync();
    if (await rdr.ReadAsync())
    {
        return Results.Ok(new
        {
            total = rdr.IsDBNull("total") ? 0 : rdr.GetInt32("total"),
            negCount = rdr.IsDBNull("neg_count") ? 0 : rdr.GetInt32("neg_count"),
            negExistingCount = rdr.IsDBNull("neg_existing_count") ? 0 : rdr.GetInt32("neg_existing_count"),
            negNewCount = rdr.IsDBNull("neg_new_count") ? 0 : rdr.GetInt32("neg_new_count")
        });
    }
    return Results.Ok(new { total = 0, negCount = 0, negExistingCount = 0, negNewCount = 0 });
});

app.MapGet("/api/skus", async (string? search, bool? negOnly, bool? noPhotoOnly) =>
{
    await using var conn = new MySqlConnection(GetConnStr());
    await conn.OpenAsync();

    var sql = @"
SELECT
    s.sku_id,
    s.sku_code,
    s.title,
    COALESCE(NULLIF(TRIM(s.image_path), ''), (
        SELECT NULLIF(TRIM(ms.image_path), '')
        FROM marketplace_listings ml
        JOIN listing_bundle_items lbi ON lbi.listing_id = ml.listing_id
        JOIN internal_skus ms ON ms.sku_id = lbi.sku_id
        WHERE ml.platform_sku = s.sku_code
          AND ms.sku_id <> s.sku_id
          AND NULLIF(TRIM(ms.image_path), '') IS NOT NULL
        LIMIT 1
    )) AS effective_image_path,
    COALESCE((
        SELECT SUM(m.qty_delta)
        FROM inventory_movements m
        WHERE m.sku_id = s.sku_id
    ), 0) AS on_hand,
    (
        SELECT COUNT(*)
        FROM inventory_lots l
        WHERE l.sku_id = s.sku_id
    ) AS lot_count,
    ll.lot_id AS latest_lot_id,
    ll.received_at AS latest_lot_date,
    ll.unit_cost AS latest_lot_cost,
    ll.qty_received AS latest_lot_qty_received,
    ll.qty_remaining AS latest_lot_qty_remaining,
    ll.source_ref AS latest_lot_source_ref,
    ll.item_description AS latest_lot_item_desc,
    COALESCE(ll.unit_cost, (
        SELECT m2.unit_cost
        FROM inventory_movements m2
        WHERE m2.sku_id = s.sku_id AND m2.unit_cost IS NOT NULL AND m2.unit_cost > 0
        ORDER BY m2.created_at DESC
        LIMIT 1
    ), 0) AS last_cost,
    (
        SELECT COUNT(*)
        FROM listing_bundle_items lbi2
        WHERE lbi2.sku_id = s.sku_id
    ) AS mapping_count,
    (
        SELECT GROUP_CONCAT(DISTINCT CONCAT(ml2.platform, ':', ml2.platform_sku) ORDER BY ml2.platform SEPARATOR ', ')
        FROM listing_bundle_items lbi3
        JOIN marketplace_listings ml2 ON ml2.listing_id = lbi3.listing_id
        WHERE lbi3.sku_id = s.sku_id
    ) AS mapped_listings
FROM internal_skus s
LEFT JOIN inventory_lots ll ON ll.lot_id = (
    SELECT l2.lot_id
    FROM inventory_lots l2
    WHERE l2.sku_id = s.sku_id
    ORDER BY l2.received_at DESC, l2.lot_id DESC
    LIMIT 1
)
WHERE 1 = 1
";

    await using var cmd = new MySqlCommand { Connection = conn };
    if (!string.IsNullOrWhiteSpace(search))
    {
        sql += " AND (s.sku_code LIKE @q OR s.title LIKE @q) ";
        cmd.Parameters.AddWithValue("@q", $"%{search.Trim()}%");
    }

    sql += " HAVING 1 = 1 ";
    if (negOnly == true)
        sql += " AND on_hand < 0 ";
    if (noPhotoOnly == true)
        sql += " AND (effective_image_path IS NULL OR TRIM(effective_image_path) = '') ";

    sql += " ORDER BY on_hand ASC, s.sku_code ASC; ";
    cmd.CommandText = sql;

    var rows = new List<object>();
    await using var rdr = await cmd.ExecuteReaderAsync();
    while (await rdr.ReadAsync())
    {
        var img = rdr.IsDBNull("effective_image_path") ? null : rdr.GetString("effective_image_path");
        rows.Add(new
        {
            skuId = rdr.GetUInt64("sku_id"),
            skuCode = rdr.GetString("sku_code"),
            title = rdr.IsDBNull("title") ? "" : rdr.GetString("title"),
            imagePath = img,
            photoUrl = BuildPhotoUrl(img),
            onHand = rdr.GetInt32("on_hand"),
            lastCost = rdr.IsDBNull("last_cost") ? 0m : rdr.GetDecimal("last_cost"),
            lotCount = rdr.GetInt32("lot_count"),
            latestLotId = rdr.IsDBNull("latest_lot_id") ? (ulong?)null : rdr.GetUInt64("latest_lot_id"),
            latestLotDate = rdr.IsDBNull("latest_lot_date") ? (DateTime?)null : rdr.GetDateTime("latest_lot_date"),
            latestLotCost = rdr.IsDBNull("latest_lot_cost") ? (decimal?)null : rdr.GetDecimal("latest_lot_cost"),
            latestLotQtyReceived = rdr.IsDBNull("latest_lot_qty_received") ? (int?)null : rdr.GetInt32("latest_lot_qty_received"),
            latestLotQtyRemaining = rdr.IsDBNull("latest_lot_qty_remaining") ? (int?)null : rdr.GetInt32("latest_lot_qty_remaining"),
            latestLotSourceRef = rdr.IsDBNull("latest_lot_source_ref") ? null : rdr.GetString("latest_lot_source_ref"),
            latestLotItemDesc = rdr.IsDBNull("latest_lot_item_desc") ? null : rdr.GetString("latest_lot_item_desc"),
            mappingCount = rdr.GetInt32("mapping_count"),
            mappedListings = rdr.IsDBNull("mapped_listings") ? "" : rdr.GetString("mapped_listings")
        });
    }

    return Results.Ok(rows);
});

app.MapPost("/api/skus", async (SkuCreateRequest req) =>
{
    if (string.IsNullOrWhiteSpace(req.SkuCode))
        return Results.BadRequest(new { error = "skuCode is required." });

    await using var conn = new MySqlConnection(GetConnStr());
    await conn.OpenAsync();

    await using var cmd = new MySqlCommand(@"
INSERT INTO internal_skus (sku_code, title, image_path)
VALUES (@skuCode, @title, @imagePath);
SELECT LAST_INSERT_ID();", conn);
    cmd.Parameters.AddWithValue("@skuCode", req.SkuCode.Trim());
    cmd.Parameters.AddWithValue("@title", (object?)req.Title?.Trim() ?? "");
    cmd.Parameters.AddWithValue("@imagePath", (object?)req.ImagePath?.Trim() ?? DBNull.Value);

    try
    {
        var skuId = Convert.ToUInt64(await cmd.ExecuteScalarAsync());
        return Results.Created($"/api/skus/{skuId}", new
        {
            skuId,
            skuCode = req.SkuCode.Trim(),
            title = req.Title?.Trim() ?? "",
            imagePath = req.ImagePath?.Trim()
        });
    }
    catch (MySqlException ex) when (ex.Number == 1062)
    {
        return Results.Conflict(new { error = $"SKU code '{req.SkuCode.Trim()}' already exists." });
    }
});

app.MapPut("/api/skus/{skuId:long}", async (long skuId, SkuUpdateRequest req) =>
{
    await using var conn = new MySqlConnection(GetConnStr());
    await conn.OpenAsync();

    await using var cmd = new MySqlCommand(@"
UPDATE internal_skus
SET sku_code = COALESCE(NULLIF(@skuCode, ''), sku_code),
    title = COALESCE(@title, title),
    image_path = COALESCE(@imagePath, image_path)
WHERE sku_id = @skuId;", conn);
    cmd.Parameters.AddWithValue("@skuId", skuId);
    cmd.Parameters.AddWithValue("@skuCode", (object?)req.SkuCode?.Trim() ?? DBNull.Value);
    cmd.Parameters.AddWithValue("@title", (object?)req.Title?.Trim() ?? DBNull.Value);
    cmd.Parameters.AddWithValue("@imagePath", (object?)req.ImagePath?.Trim() ?? DBNull.Value);

    var affected = await cmd.ExecuteNonQueryAsync();
    return affected == 0 ? Results.NotFound(new { error = "SKU not found." }) : Results.Ok(new { ok = true, skuId });
});

app.MapDelete("/api/skus/{skuId:long}", async (long skuId) =>
{
    await using var conn = new MySqlConnection(GetConnStr());
    await conn.OpenAsync();

    await using var cmd = new MySqlCommand("DELETE FROM internal_skus WHERE sku_id = @skuId;", conn);
    cmd.Parameters.AddWithValue("@skuId", skuId);

    try
    {
        var affected = await cmd.ExecuteNonQueryAsync();
        return affected == 0 ? Results.NotFound(new { error = "SKU not found." }) : Results.Ok(new { ok = true, skuId });
    }
    catch (MySqlException ex)
    {
        return Results.Conflict(new { error = $"Cannot delete SKU (referenced by lots/movements/mappings): {ex.Message}" });
    }
});

app.MapPost("/api/skus/{skuId:long}/photo", async (long skuId, HttpRequest httpReq) =>
{
    if (!httpReq.HasFormContentType)
        return Results.BadRequest(new { error = "Expected multipart/form-data with a file field named 'photo' or 'file'." });

    var form = await httpReq.ReadFormAsync();
    var file = form.Files["photo"] ?? form.Files["file"] ?? form.Files.FirstOrDefault();
    if (file == null || file.Length == 0)
        return Results.BadRequest(new { error = "No image file uploaded." });

    var allowedExts = new HashSet<string>(StringComparer.OrdinalIgnoreCase) { ".jpg", ".jpeg", ".png", ".webp", ".gif" };
    var ext = Path.GetExtension(file.FileName);
    if (!allowedExts.Contains(ext)) ext = ".jpg";

    Directory.CreateDirectory(skuImagesDir);

    await using var conn = new MySqlConnection(GetConnStr());
    await conn.OpenAsync();

    string? skuCode;
    await using (var findCmd = new MySqlCommand("SELECT sku_code FROM internal_skus WHERE sku_id = @id;", conn))
    {
        findCmd.Parameters.AddWithValue("@id", skuId);
        skuCode = (await findCmd.ExecuteScalarAsync())?.ToString();
    }
    if (skuCode == null)
        return Results.NotFound(new { error = "SKU not found." });

    var safeCode = Regex.Replace(skuCode, @"[^a-zA-Z0-9_-]", "_");
    var fileName = $"{safeCode}_{DateTime.UtcNow:yyyyMMddHHmmssfff}{ext}";
    var fullPath = Path.Combine(skuImagesDir, fileName);

    await using (var fs = File.Create(fullPath))
    {
        await file.CopyToAsync(fs);
    }

    await using var tx = await conn.BeginTransactionAsync();
    await using (var updMaster = new MySqlCommand("UPDATE internal_skus SET image_path = @path WHERE sku_id = @id;", conn, tx))
    {
        updMaster.Parameters.AddWithValue("@path", fullPath);
        updMaster.Parameters.AddWithValue("@id", skuId);
        await updMaster.ExecuteNonQueryAsync();
    }

    await using (var updChildren = new MySqlCommand(@"
UPDATE internal_skus child
JOIN marketplace_listings ml ON ml.platform_sku = child.sku_code
JOIN listing_bundle_items lbi ON lbi.listing_id = ml.listing_id
SET child.image_path = @path
WHERE lbi.sku_id = @id;", conn, tx))
    {
        updChildren.Parameters.AddWithValue("@path", fullPath);
        updChildren.Parameters.AddWithValue("@id", skuId);
        await updChildren.ExecuteNonQueryAsync();
    }

    await tx.CommitAsync();

    return Results.Ok(new
    {
        ok = true,
        skuId,
        imagePath = fullPath,
        photoUrl = BuildPhotoUrl(fullPath)
    });
}).DisableAntiforgery();

app.MapDelete("/api/skus/{skuId:long}/photo", async (long skuId) =>
{
    await using var conn = new MySqlConnection(GetConnStr());
    await conn.OpenAsync();
    await using var cmd = new MySqlCommand("UPDATE internal_skus SET image_path = NULL WHERE sku_id = @id;", conn);
    cmd.Parameters.AddWithValue("@id", skuId);
    var affected = await cmd.ExecuteNonQueryAsync();
    return affected == 0 ? Results.NotFound(new { error = "SKU not found." }) : Results.Ok(new { ok = true, skuId });
});

app.MapPost("/api/skus/merge", async (SkuMergeRequest req) =>
{
    if (req.TargetSkuId <= 0 || req.SourceSkuId <= 0 || req.TargetSkuId == req.SourceSkuId)
        return Results.BadRequest(new { error = "Valid, distinct sourceSkuId and targetSkuId are required." });

    await using var conn = new MySqlConnection(GetConnStr());
    await conn.OpenAsync();
    await using var tx = await conn.BeginTransactionAsync();

    string? sourceCode, targetImage;
    await using (var q = new MySqlCommand("SELECT sku_code FROM internal_skus WHERE sku_id = @id;", conn, tx))
    {
        q.Parameters.AddWithValue("@id", req.SourceSkuId);
        sourceCode = (await q.ExecuteScalarAsync())?.ToString();
    }
    await using (var q = new MySqlCommand("SELECT image_path FROM internal_skus WHERE sku_id = @id;", conn, tx))
    {
        q.Parameters.AddWithValue("@id", req.TargetSkuId);
        targetImage = (await q.ExecuteScalarAsync())?.ToString();
    }

    if (sourceCode == null)
    {
        await tx.RollbackAsync();
        return Results.NotFound(new { error = "Source SKU not found." });
    }

    await using (var moveLots = new MySqlCommand("UPDATE inventory_lots SET sku_id = @target WHERE sku_id = @source;", conn, tx))
    {
        moveLots.Parameters.AddWithValue("@target", req.TargetSkuId);
        moveLots.Parameters.AddWithValue("@source", req.SourceSkuId);
        await moveLots.ExecuteNonQueryAsync();
    }
    await using (var moveMovs = new MySqlCommand("UPDATE inventory_movements SET sku_id = @target WHERE sku_id = @source;", conn, tx))
    {
        moveMovs.Parameters.AddWithValue("@target", req.TargetSkuId);
        moveMovs.Parameters.AddWithValue("@source", req.SourceSkuId);
        await moveMovs.ExecuteNonQueryAsync();
    }

    await using (var moveMap = new MySqlCommand(@"
INSERT IGNORE INTO listing_bundle_items (listing_id, sku_id, component_qty)
SELECT listing_id, @target, 1
FROM listing_bundle_items
WHERE sku_id = @source;
DELETE FROM listing_bundle_items WHERE sku_id = @source;", conn, tx))
    {
        moveMap.Parameters.AddWithValue("@target", req.TargetSkuId);
        moveMap.Parameters.AddWithValue("@source", req.SourceSkuId);
        await moveMap.ExecuteNonQueryAsync();
    }

    await using (var autoMap = new MySqlCommand(@"
INSERT IGNORE INTO listing_bundle_items (listing_id, sku_id, component_qty)
SELECT listing_id, @target, 1
FROM marketplace_listings
WHERE platform_sku = @sourceCode;", conn, tx))
    {
        autoMap.Parameters.AddWithValue("@target", req.TargetSkuId);
        autoMap.Parameters.AddWithValue("@sourceCode", sourceCode);
        await autoMap.ExecuteNonQueryAsync();
    }

    if (!string.IsNullOrWhiteSpace(targetImage))
    {
        await using var copyImg = new MySqlCommand("UPDATE internal_skus SET image_path = @img WHERE sku_id = @source;", conn, tx);
        copyImg.Parameters.AddWithValue("@img", targetImage);
        copyImg.Parameters.AddWithValue("@source", req.SourceSkuId);
        await copyImg.ExecuteNonQueryAsync();
    }

    await tx.CommitAsync();
    return Results.Ok(new { ok = true, targetSkuId = req.TargetSkuId, sourceSkuId = req.SourceSkuId });
});

// ---------------------------------------------------------------------------
// Inventory Lots (GET with inherited icon, POST, POST /{lotId}/add-qty,
//                 PUT with movement ADJUSTMENT sync, DELETE with reversing ADJUSTMENT)
// ---------------------------------------------------------------------------
app.MapGet("/api/lots", async (string? search, long? skuId) =>
{
    await using var conn = new MySqlConnection(GetConnStr());
    await conn.OpenAsync();

    var sql = @"
SELECT
    l.lot_id,
    l.sku_id,
    s.sku_code,
    s.title AS sku_title,
    COALESCE(NULLIF(TRIM(s.image_path), ''), (
        SELECT NULLIF(TRIM(ms.image_path), '')
        FROM marketplace_listings ml
        JOIN listing_bundle_items lbi ON lbi.listing_id = ml.listing_id
        JOIN internal_skus ms ON ms.sku_id = lbi.sku_id
        WHERE ml.platform_sku = s.sku_code
          AND ms.sku_id <> s.sku_id
          AND NULLIF(TRIM(ms.image_path), '') IS NOT NULL
        LIMIT 1
    )) AS effective_image_path,
    l.item_description,
    l.received_at,
    l.source_ref,
    l.unit_cost,
    l.qty_received,
    l.qty_remaining
FROM inventory_lots l
JOIN internal_skus s ON s.sku_id = l.sku_id
WHERE 1 = 1
";
    await using var cmd = new MySqlCommand { Connection = conn };
    if (skuId.HasValue)
    {
        sql += " AND l.sku_id = @skuId ";
        cmd.Parameters.AddWithValue("@skuId", skuId.Value);
    }
    if (!string.IsNullOrWhiteSpace(search))
    {
        sql += " AND (CAST(l.lot_id AS CHAR) LIKE @q OR s.sku_code LIKE @q OR s.title LIKE @q OR l.item_description LIKE @q OR l.source_ref LIKE @q) ";
        cmd.Parameters.AddWithValue("@q", $"%{search.Trim()}%");
    }
    sql += " ORDER BY l.received_at DESC, l.lot_id DESC; ";
    cmd.CommandText = sql;

    var rows = new List<object>();
    await using var rdr = await cmd.ExecuteReaderAsync();
    while (await rdr.ReadAsync())
    {
        var img = rdr.IsDBNull("effective_image_path") ? null : rdr.GetString("effective_image_path");
        rows.Add(new
        {
            lotId = rdr.GetUInt64("lot_id"),
            skuId = rdr.GetUInt64("sku_id"),
            skuCode = rdr.GetString("sku_code"),
            skuTitle = rdr.IsDBNull("sku_title") ? "" : rdr.GetString("sku_title"),
            photoUrl = BuildPhotoUrl(img),
            itemDescription = rdr.IsDBNull("item_description") ? "" : rdr.GetString("item_description"),
            receivedAt = rdr.GetDateTime("received_at"),
            sourceRef = rdr.IsDBNull("source_ref") ? "" : rdr.GetString("source_ref"),
            unitCost = rdr.GetDecimal("unit_cost"),
            qtyReceived = rdr.GetInt32("qty_received"),
            qtyRemaining = rdr.GetInt32("qty_remaining")
        });
    }
    return Results.Ok(rows);
});

app.MapPost("/api/lots", async (LotCreateRequest req) =>
{
    if (req.QtyReceived <= 0)
        return Results.BadRequest(new { error = "qtyReceived must be greater than 0." });
    if (req.UnitCost < 0)
        return Results.BadRequest(new { error = "unitCost cannot be negative." });

    await using var conn = new MySqlConnection(GetConnStr());
    await conn.OpenAsync();
    await using var tx = await conn.BeginTransactionAsync();

    ulong resolvedSkuId;
    string skuTitle = "";

    if (req.SkuId.HasValue && req.SkuId.Value > 0)
    {
        await using var chk = new MySqlCommand("SELECT sku_id, title FROM internal_skus WHERE sku_id = @id;", conn, tx);
        chk.Parameters.AddWithValue("@id", req.SkuId.Value);
        await using var r = await chk.ExecuteReaderAsync();
        if (!await r.ReadAsync())
        {
            await tx.RollbackAsync();
            return Results.NotFound(new { error = $"SKU ID {req.SkuId.Value} not found." });
        }
        resolvedSkuId = r.GetUInt64("sku_id");
        skuTitle = r.IsDBNull("title") ? "" : r.GetString("title");
    }
    else if (!string.IsNullOrWhiteSpace(req.SkuCode))
    {
        await using var chk = new MySqlCommand("SELECT sku_id, title FROM internal_skus WHERE sku_code = @code;", conn, tx);
        chk.Parameters.AddWithValue("@code", req.SkuCode.Trim());
        await using var r = await chk.ExecuteReaderAsync();
        if (!await r.ReadAsync())
        {
            await tx.RollbackAsync();
            return Results.NotFound(new { error = $"SKU code '{req.SkuCode.Trim()}' not found." });
        }
        resolvedSkuId = r.GetUInt64("sku_id");
        skuTitle = r.IsDBNull("title") ? "" : r.GetString("title");
    }
    else
    {
        await tx.RollbackAsync();
        return Results.BadRequest(new { error = "Either skuId or skuCode is required." });
    }

    var effectiveReceivedAt = req.ReceivedAt ?? DateTime.Now;
    var effectiveQtyRem = req.QtyRemaining ?? req.QtyReceived;
    var effectiveItemDesc = string.IsNullOrWhiteSpace(req.ItemDescription) ? skuTitle : req.ItemDescription.Trim();
    var effectiveSourceRef = req.SourceRef?.Trim() ?? "";

    ulong newLotId;
    await using (var insLot = new MySqlCommand(@"
INSERT INTO inventory_lots (item_description, sku_id, received_at, source_ref, unit_cost, qty_received, qty_remaining)
VALUES (@desc, @skuId, @receivedAt, @sourceRef, @unitCost, @qtyReceived, @qtyRemaining);
SELECT LAST_INSERT_ID();", conn, tx))
    {
        insLot.Parameters.AddWithValue("@desc", effectiveItemDesc);
        insLot.Parameters.AddWithValue("@skuId", resolvedSkuId);
        insLot.Parameters.AddWithValue("@receivedAt", effectiveReceivedAt);
        insLot.Parameters.AddWithValue("@sourceRef", effectiveSourceRef);
        insLot.Parameters.AddWithValue("@unitCost", req.UnitCost);
        insLot.Parameters.AddWithValue("@qtyReceived", req.QtyReceived);
        insLot.Parameters.AddWithValue("@qtyRemaining", effectiveQtyRem);
        newLotId = Convert.ToUInt64(await insLot.ExecuteScalarAsync());
    }

    await using (var insMov = new MySqlCommand(@"
INSERT INTO inventory_movements (sku_id, movement_type, qty_delta, unit_cost, created_at)
VALUES (@skuId, 'PURCHASE', @qtyDelta, @unitCost, @createdAt);", conn, tx))
    {
        insMov.Parameters.AddWithValue("@skuId", resolvedSkuId);
        insMov.Parameters.AddWithValue("@qtyDelta", req.QtyReceived);
        insMov.Parameters.AddWithValue("@unitCost", req.UnitCost);
        insMov.Parameters.AddWithValue("@createdAt", effectiveReceivedAt);
        await insMov.ExecuteNonQueryAsync();
    }

    await tx.CommitAsync();

    return Results.Created($"/api/lots/{newLotId}", new
    {
        lotId = newLotId,
        skuId = resolvedSkuId,
        itemDescription = effectiveItemDesc,
        receivedAt = effectiveReceivedAt,
        sourceRef = effectiveSourceRef,
        unitCost = req.UnitCost,
        qtyReceived = req.QtyReceived,
        qtyRemaining = effectiveQtyRem
    });
});

app.MapPost("/api/lots/{lotId:long}/add-qty", async (long lotId, LotAddQtyRequest req) =>
{
    if (req.AddQty <= 0)
        return Results.BadRequest(new { error = "addQty must be greater than 0." });
    if (req.UnitCost.HasValue && req.UnitCost.Value < 0)
        return Results.BadRequest(new { error = "unitCost cannot be negative." });

    await using var conn = new MySqlConnection(GetConnStr());
    await conn.OpenAsync();
    await using var tx = await conn.BeginTransactionAsync();

    ulong skuId;
    decimal currentCost;
    string? currentSourceRef, currentItemDesc;
    DateTime currentReceivedAt;
    int currentQtyReceived, currentQtyRemaining;

    await using (var selCmd = new MySqlCommand(@"
SELECT sku_id, unit_cost, source_ref, item_description, received_at, qty_received, qty_remaining
FROM inventory_lots
WHERE lot_id = @lotId
FOR UPDATE;", conn, tx))
    {
        selCmd.Parameters.AddWithValue("@lotId", lotId);
        await using var rdr = await selCmd.ExecuteReaderAsync();
        if (!await rdr.ReadAsync())
        {
            await tx.RollbackAsync();
            return Results.NotFound(new { error = $"Lot {lotId} not found." });
        }
        skuId = rdr.GetUInt64("sku_id");
        currentCost = rdr.GetDecimal("unit_cost");
        currentSourceRef = rdr.IsDBNull("source_ref") ? null : rdr.GetString("source_ref");
        currentItemDesc = rdr.IsDBNull("item_description") ? null : rdr.GetString("item_description");
        currentReceivedAt = rdr.GetDateTime("received_at");
        currentQtyReceived = rdr.GetInt32("qty_received");
        currentQtyRemaining = rdr.GetInt32("qty_remaining");
    }

    var effectiveCost = req.UnitCost.HasValue && req.UnitCost.Value >= 0 ? req.UnitCost.Value : currentCost;
    var effectiveSourceRef = !string.IsNullOrWhiteSpace(req.SourceRef) ? req.SourceRef.Trim() : (currentSourceRef ?? "");
    var effectiveItemDesc = !string.IsNullOrWhiteSpace(req.ItemDescription) ? req.ItemDescription.Trim() : (currentItemDesc ?? "");
    // Preserve original inventory_lots.received_at; use req.ReceivedAt ?? DateTime.Now only for the movement ledger row
    var movementCreatedAt = req.ReceivedAt ?? DateTime.Now;

    await using (var updLot = new MySqlCommand(@"
UPDATE inventory_lots
SET qty_received = qty_received + @addQty,
    qty_remaining = qty_remaining + @addQty,
    unit_cost = @unitCost,
    source_ref = @sourceRef,
    item_description = @itemDesc
WHERE lot_id = @lotId;", conn, tx))
    {
        updLot.Parameters.AddWithValue("@addQty", req.AddQty);
        updLot.Parameters.AddWithValue("@unitCost", effectiveCost);
        updLot.Parameters.AddWithValue("@sourceRef", effectiveSourceRef);
        updLot.Parameters.AddWithValue("@itemDesc", effectiveItemDesc);
        updLot.Parameters.AddWithValue("@lotId", lotId);
        await updLot.ExecuteNonQueryAsync();
    }

    await using (var insMov = new MySqlCommand(@"
INSERT INTO inventory_movements (sku_id, movement_type, qty_delta, unit_cost, created_at)
VALUES (@skuId, 'PURCHASE', @qtyDelta, @unitCost, @createdAt);", conn, tx))
    {
        insMov.Parameters.AddWithValue("@skuId", skuId);
        insMov.Parameters.AddWithValue("@qtyDelta", req.AddQty);
        insMov.Parameters.AddWithValue("@unitCost", effectiveCost);
        insMov.Parameters.AddWithValue("@createdAt", movementCreatedAt);
        await insMov.ExecuteNonQueryAsync();
    }

    await tx.CommitAsync();

    return Results.Ok(new
    {
        lotId = (ulong)lotId,
        skuId,
        qtyReceived = currentQtyReceived + req.AddQty,
        qtyRemaining = currentQtyRemaining + req.AddQty,
        unitCost = effectiveCost,
        sourceRef = effectiveSourceRef,
        itemDescription = effectiveItemDesc,
        receivedAt = currentReceivedAt
    });
});

app.MapPut("/api/lots/{lotId:long}", async (long lotId, LotUpdateRequest req) =>
{
    await using var conn = new MySqlConnection(GetConnStr());
    await conn.OpenAsync();
    await using var tx = await conn.BeginTransactionAsync();

    ulong skuId;
    int oldQtyRemaining;
    decimal oldUnitCost;

    await using (var sel = new MySqlCommand(
        "SELECT sku_id, qty_remaining, unit_cost FROM inventory_lots WHERE lot_id = @lotId FOR UPDATE;", conn, tx))
    {
        sel.Parameters.AddWithValue("@lotId", lotId);
        await using var rdr = await sel.ExecuteReaderAsync();
        if (!await rdr.ReadAsync())
        {
            await tx.RollbackAsync();
            return Results.NotFound(new { error = "Lot not found." });
        }
        skuId = rdr.GetUInt64("sku_id");
        oldQtyRemaining = rdr.GetInt32("qty_remaining");
        oldUnitCost = rdr.GetDecimal("unit_cost");
    }

    var effectiveCost = req.UnitCost ?? oldUnitCost;

    await using (var cmd = new MySqlCommand(@"
UPDATE inventory_lots
SET item_description = COALESCE(@desc, item_description),
    received_at = COALESCE(@receivedAt, received_at),
    source_ref = COALESCE(@sourceRef, source_ref),
    unit_cost = COALESCE(@unitCost, unit_cost),
    qty_received = COALESCE(@qtyReceived, qty_received),
    qty_remaining = COALESCE(@qtyRemaining, qty_remaining)
WHERE lot_id = @lotId;", conn, tx))
    {
        cmd.Parameters.AddWithValue("@lotId", lotId);
        cmd.Parameters.AddWithValue("@desc", (object?)req.ItemDescription?.Trim() ?? DBNull.Value);
        cmd.Parameters.AddWithValue("@receivedAt", (object?)req.ReceivedAt ?? DBNull.Value);
        cmd.Parameters.AddWithValue("@sourceRef", (object?)req.SourceRef?.Trim() ?? DBNull.Value);
        cmd.Parameters.AddWithValue("@unitCost", (object?)req.UnitCost ?? DBNull.Value);
        cmd.Parameters.AddWithValue("@qtyReceived", (object?)req.QtyReceived ?? DBNull.Value);
        cmd.Parameters.AddWithValue("@qtyRemaining", (object?)req.QtyRemaining ?? DBNull.Value);
        await cmd.ExecuteNonQueryAsync();
    }

    // Sync inventory_movements with ADJUSTMENT delta if qty_remaining changed
    int delta = 0;
    if (req.QtyRemaining.HasValue && req.QtyRemaining.Value != oldQtyRemaining)
    {
        delta = req.QtyRemaining.Value - oldQtyRemaining;
        await using var insAdj = new MySqlCommand(@"
INSERT INTO inventory_movements (sku_id, movement_type, qty_delta, unit_cost, created_at)
VALUES (@skuId, 'ADJUSTMENT', @delta, @cost, @dt);", conn, tx);
        insAdj.Parameters.AddWithValue("@skuId", skuId);
        insAdj.Parameters.AddWithValue("@delta", delta);
        insAdj.Parameters.AddWithValue("@cost", effectiveCost);
        insAdj.Parameters.AddWithValue("@dt", DateTime.Now);
        await insAdj.ExecuteNonQueryAsync();
    }

    await tx.CommitAsync();
    return Results.Ok(new { ok = true, lotId, adjustmentDelta = delta });
});

app.MapDelete("/api/lots/{lotId:long}", async (long lotId) =>
{
    await using var conn = new MySqlConnection(GetConnStr());
    await conn.OpenAsync();
    await using var tx = await conn.BeginTransactionAsync();

    ulong skuId;
    int oldQtyRemaining;
    decimal oldUnitCost;

    await using (var sel = new MySqlCommand(
        "SELECT sku_id, qty_remaining, unit_cost FROM inventory_lots WHERE lot_id = @lotId FOR UPDATE;", conn, tx))
    {
        sel.Parameters.AddWithValue("@lotId", lotId);
        await using var rdr = await sel.ExecuteReaderAsync();
        if (!await rdr.ReadAsync())
        {
            await tx.RollbackAsync();
            return Results.NotFound(new { error = "Lot not found." });
        }
        skuId = rdr.GetUInt64("sku_id");
        oldQtyRemaining = rdr.GetInt32("qty_remaining");
        oldUnitCost = rdr.GetDecimal("unit_cost");
    }

    await using (var del = new MySqlCommand("DELETE FROM inventory_lots WHERE lot_id = @lotId;", conn, tx))
    {
        del.Parameters.AddWithValue("@lotId", lotId);
        await del.ExecuteNonQueryAsync();
    }

    // Reversing ADJUSTMENT movement so on_hand stays accurate
    if (oldQtyRemaining != 0)
    {
        await using var insRev = new MySqlCommand(@"
INSERT INTO inventory_movements (sku_id, movement_type, qty_delta, unit_cost, created_at)
VALUES (@skuId, 'ADJUSTMENT', @delta, @cost, @dt);", conn, tx);
        insRev.Parameters.AddWithValue("@skuId", skuId);
        insRev.Parameters.AddWithValue("@delta", -oldQtyRemaining);
        insRev.Parameters.AddWithValue("@cost", oldUnitCost);
        insRev.Parameters.AddWithValue("@dt", DateTime.Now);
        await insRev.ExecuteNonQueryAsync();
    }

    await tx.CommitAsync();
    return Results.Ok(new { ok = true, lotId, reversedQty = -oldQtyRemaining });
});

// ---------------------------------------------------------------------------
// Mappings (GET, POST, DELETE)
// ---------------------------------------------------------------------------
app.MapGet("/api/mappings", async () =>
{
    await using var conn = new MySqlConnection(GetConnStr());
    await conn.OpenAsync();

    await using var cmd = new MySqlCommand(@"
SELECT
    ml.listing_id,
    ml.platform,
    ml.platform_sku,
    ml.listing_title,
    lbi.sku_id,
    s.sku_code,
    s.title AS sku_title,
    lbi.component_qty
FROM listing_bundle_items lbi
JOIN marketplace_listings ml ON ml.listing_id = lbi.listing_id
JOIN internal_skus s ON s.sku_id = lbi.sku_id
ORDER BY s.sku_code ASC, ml.platform ASC, ml.platform_sku ASC;", conn);

    var rows = new List<object>();
    await using var rdr = await cmd.ExecuteReaderAsync();
    while (await rdr.ReadAsync())
    {
        rows.Add(new
        {
            listingId = rdr.GetUInt64("listing_id"),
            platform = rdr.GetString("platform"),
            platformSku = rdr.GetString("platform_sku"),
            listingTitle = rdr.IsDBNull("listing_title") ? "" : rdr.GetString("listing_title"),
            skuId = rdr.GetUInt64("sku_id"),
            skuCode = rdr.GetString("sku_code"),
            skuTitle = rdr.IsDBNull("sku_title") ? "" : rdr.GetString("sku_title"),
            componentQty = rdr.GetInt32("component_qty")
        });
    }
    return Results.Ok(rows);
});

app.MapPost("/api/mappings", async (MappingCreateRequest req) =>
{
    if (string.IsNullOrWhiteSpace(req.Platform) || string.IsNullOrWhiteSpace(req.PlatformSku) || req.SkuId <= 0)
        return Results.BadRequest(new { error = "platform, platformSku, and skuId are required." });

    await using var conn = new MySqlConnection(GetConnStr());
    await conn.OpenAsync();
    await using var tx = await conn.BeginTransactionAsync();

    var platform = req.Platform.Trim().ToUpperInvariant();
    var platformSku = req.PlatformSku.Trim();

    ulong listingId;
    await using (var findListing = new MySqlCommand(@"
SELECT listing_id FROM marketplace_listings
WHERE platform = @p AND platform_sku = @ps LIMIT 1;", conn, tx))
    {
        findListing.Parameters.AddWithValue("@p", platform);
        findListing.Parameters.AddWithValue("@ps", platformSku);
        var existing = await findListing.ExecuteScalarAsync();
        if (existing != null)
        {
            listingId = Convert.ToUInt64(existing);
        }
        else
        {
            await using var insListing = new MySqlCommand(@"
INSERT INTO marketplace_listings (platform, platform_sku, listing_title)
VALUES (@p, @ps, @lt);
SELECT LAST_INSERT_ID();", conn, tx);
            insListing.Parameters.AddWithValue("@p", platform);
            insListing.Parameters.AddWithValue("@ps", platformSku);
            insListing.Parameters.AddWithValue("@lt", (object?)req.ListingTitle?.Trim() ?? "");
            listingId = Convert.ToUInt64(await insListing.ExecuteScalarAsync());
        }
    }

    await using (var insMap = new MySqlCommand(@"
INSERT INTO listing_bundle_items (listing_id, sku_id, component_qty)
VALUES (@lid, @sid, 1)
ON DUPLICATE KEY UPDATE component_qty = 1;", conn, tx))
    {
        insMap.Parameters.AddWithValue("@lid", listingId);
        insMap.Parameters.AddWithValue("@sid", req.SkuId);
        await insMap.ExecuteNonQueryAsync();
    }

    await using (var copyPhoto = new MySqlCommand(@"
UPDATE internal_skus child
JOIN internal_skus master ON master.sku_id = @sid
SET child.image_path = master.image_path
WHERE child.sku_code = @ps
  AND NULLIF(TRIM(master.image_path), '') IS NOT NULL;", conn, tx))
    {
        copyPhoto.Parameters.AddWithValue("@sid", req.SkuId);
        copyPhoto.Parameters.AddWithValue("@ps", platformSku);
        await copyPhoto.ExecuteNonQueryAsync();
    }

    await tx.CommitAsync();
    return Results.Ok(new { ok = true, listingId, platform, platformSku, skuId = req.SkuId, componentQty = 1 });
});

app.MapDelete("/api/mappings/{listingId:long}/{skuId:long}", async (long listingId, long skuId) =>
{
    await using var conn = new MySqlConnection(GetConnStr());
    await conn.OpenAsync();
    await using var cmd = new MySqlCommand(
        "DELETE FROM listing_bundle_items WHERE listing_id = @lid AND sku_id = @sid;", conn);
    cmd.Parameters.AddWithValue("@lid", listingId);
    cmd.Parameters.AddWithValue("@sid", skuId);
    var affected = await cmd.ExecuteNonQueryAsync();
    return affected == 0 ? Results.NotFound(new { error = "Mapping not found." }) : Results.Ok(new { ok = true });
});

// ---------------------------------------------------------------------------
// Expenses (GET, POST with duplicate blocking, PUT, DELETE)
// ---------------------------------------------------------------------------
app.MapGet("/api/expenses", async (string? startDate, string? endDate, string? search) =>
{
    await using var conn = new MySqlConnection(GetConnStr());
    await conn.OpenAsync();

    var sql = @"
SELECT expense_id, expense_date, category, vendor, amount, receipt_ref, schedule_c_line, notes
FROM expenses
WHERE 1 = 1
";
    await using var cmd = new MySqlCommand { Connection = conn };
    if (DateTime.TryParse(startDate, out var sd))
    {
        sql += " AND expense_date >= @sd ";
        cmd.Parameters.AddWithValue("@sd", sd.Date);
    }
    if (DateTime.TryParse(endDate, out var ed))
    {
        sql += " AND expense_date <= @ed ";
        cmd.Parameters.AddWithValue("@ed", ed.Date);
    }
    if (!string.IsNullOrWhiteSpace(search))
    {
        sql += " AND (category LIKE @q OR vendor LIKE @q OR receipt_ref LIKE @q OR notes LIKE @q) ";
        cmd.Parameters.AddWithValue("@q", $"%{search.Trim()}%");
    }
    sql += " ORDER BY expense_date DESC, expense_id DESC; ";
    cmd.CommandText = sql;

    var rows = new List<object>();
    await using var rdr = await cmd.ExecuteReaderAsync();
    while (await rdr.ReadAsync())
    {
        rows.Add(new
        {
            expenseId = rdr.GetUInt64("expense_id"),
            expenseDate = rdr.GetDateTime("expense_date").ToString("yyyy-MM-dd"),
            category = rdr.IsDBNull("category") ? "" : rdr.GetString("category"),
            vendor = rdr.IsDBNull("vendor") ? "" : rdr.GetString("vendor"),
            amount = rdr.GetDecimal("amount"),
            receiptRef = rdr.IsDBNull("receipt_ref") ? "" : rdr.GetString("receipt_ref"),
            scheduleCLine = rdr.IsDBNull("schedule_c_line") ? "" : rdr.GetString("schedule_c_line"),
            notes = rdr.IsDBNull("notes") ? "" : rdr.GetString("notes")
        });
    }
    return Results.Ok(rows);
});

app.MapPost("/api/expenses", async (ExpenseRequest req) =>
{
    var expDate = (req.ExpenseDate ?? DateTime.Today).Date;
    var cat = req.Category?.Trim() ?? "";
    var vendor = req.Vendor?.Trim() ?? "";
    var receiptRef = req.ReceiptRef?.Trim() ?? "";

    await using var conn = new MySqlConnection(GetConnStr());
    await conn.OpenAsync();

    // Duplicate blocking unless allowDuplicate = true
    if (!req.AllowDuplicate)
    {
        await using var dupCmd = new MySqlCommand(@"
SELECT expense_id FROM expenses
WHERE expense_date = @d
  AND COALESCE(category, '') = @cat
  AND COALESCE(vendor, '') = @vendor
  AND amount = @amt
  AND COALESCE(receipt_ref, '') = @ref
LIMIT 1;", conn);
        dupCmd.Parameters.AddWithValue("@d", expDate);
        dupCmd.Parameters.AddWithValue("@cat", cat);
        dupCmd.Parameters.AddWithValue("@vendor", vendor);
        dupCmd.Parameters.AddWithValue("@amt", req.Amount);
        dupCmd.Parameters.AddWithValue("@ref", receiptRef);
        var existingId = await dupCmd.ExecuteScalarAsync();
        if (existingId != null)
        {
            return Results.Conflict(new
            {
                isDuplicate = true,
                existingExpenseId = Convert.ToUInt64(existingId),
                error = $"Duplicate expense detected on {expDate:yyyy-MM-dd} ({vendor} / {cat} for {req.Amount:C})."
            });
        }
    }

    await using var cmd = new MySqlCommand(@"
INSERT INTO expenses (expense_date, category, vendor, amount, receipt_ref, schedule_c_line, notes)
VALUES (@d, @cat, @vendor, @amt, @ref, @line, @notes);
SELECT LAST_INSERT_ID();", conn);
    cmd.Parameters.AddWithValue("@d", expDate);
    cmd.Parameters.AddWithValue("@cat", cat);
    cmd.Parameters.AddWithValue("@vendor", vendor);
    cmd.Parameters.AddWithValue("@amt", req.Amount);
    cmd.Parameters.AddWithValue("@ref", receiptRef);
    cmd.Parameters.AddWithValue("@line", req.ScheduleCLine?.Trim() ?? "");
    cmd.Parameters.AddWithValue("@notes", req.Notes?.Trim() ?? "");

    var id = Convert.ToUInt64(await cmd.ExecuteScalarAsync());
    return Results.Created($"/api/expenses/{id}", new { expenseId = id });
});

app.MapPut("/api/expenses/{expenseId:long}", async (long expenseId, ExpenseRequest req) =>
{
    await using var conn = new MySqlConnection(GetConnStr());
    await conn.OpenAsync();
    await using var cmd = new MySqlCommand(@"
UPDATE expenses
SET expense_date = COALESCE(@d, expense_date),
    category = COALESCE(@cat, category),
    vendor = COALESCE(@vendor, vendor),
    amount = @amt,
    receipt_ref = COALESCE(@ref, receipt_ref),
    schedule_c_line = COALESCE(@line, schedule_c_line),
    notes = COALESCE(@notes, notes)
WHERE expense_id = @id;", conn);
    cmd.Parameters.AddWithValue("@id", expenseId);
    cmd.Parameters.AddWithValue("@d", (object?)req.ExpenseDate ?? DBNull.Value);
    cmd.Parameters.AddWithValue("@cat", (object?)req.Category?.Trim() ?? DBNull.Value);
    cmd.Parameters.AddWithValue("@vendor", (object?)req.Vendor?.Trim() ?? DBNull.Value);
    cmd.Parameters.AddWithValue("@amt", req.Amount);
    cmd.Parameters.AddWithValue("@ref", (object?)req.ReceiptRef?.Trim() ?? DBNull.Value);
    cmd.Parameters.AddWithValue("@line", (object?)req.ScheduleCLine?.Trim() ?? DBNull.Value);
    cmd.Parameters.AddWithValue("@notes", (object?)req.Notes?.Trim() ?? DBNull.Value);

    var affected = await cmd.ExecuteNonQueryAsync();
    return affected == 0 ? Results.NotFound() : Results.Ok(new { ok = true, expenseId });
});

app.MapDelete("/api/expenses/{expenseId:long}", async (long expenseId) =>
{
    await using var conn = new MySqlConnection(GetConnStr());
    await conn.OpenAsync();
    await using var cmd = new MySqlCommand("DELETE FROM expenses WHERE expense_id = @id;", conn);
    cmd.Parameters.AddWithValue("@id", expenseId);
    var affected = await cmd.ExecuteNonQueryAsync();
    return affected == 0 ? Results.NotFound() : Results.Ok(new { ok = true });
});

// ---------------------------------------------------------------------------
// Transactions (GET, POST with duplicate blocking, PUT, DELETE)
// ---------------------------------------------------------------------------
app.MapGet("/api/transactions", async (string? startDate, string? endDate, string? platform, string? sku, string? txnType, string? search) =>
{
    await using var conn = new MySqlConnection(GetConnStr());
    await conn.OpenAsync();

    var sql = @"
SELECT t.txn_id, t.platform, t.external_txn_id, t.posted_at, t.txn_type, t.amount, t.quantity,
       t.product_sales, t.shipping_credits, t.selling_fees, t.fba_fees, t.other_fees,
       t.platform_sku, t.external_order_id, t.settlement_id, t.description,
       (
           SELECT NULLIF(TRIM(s.image_path), '')
           FROM internal_skus s
           WHERE s.sku_code = t.platform_sku
           LIMIT 1
       ) AS direct_img
FROM transactions t
WHERE 1 = 1
";
    await using var cmd = new MySqlCommand { Connection = conn };
    if (DateTime.TryParse(startDate, out var sd))
    {
        sql += " AND t.posted_at >= @sd ";
        cmd.Parameters.AddWithValue("@sd", sd.Date);
    }
    if (DateTime.TryParse(endDate, out var ed))
    {
        sql += " AND t.posted_at < @ed ";
        cmd.Parameters.AddWithValue("@ed", ed.Date.AddDays(1));
    }
    if (!string.IsNullOrWhiteSpace(platform) && !platform.Equals("ALL", StringComparison.OrdinalIgnoreCase))
    {
        sql += " AND t.platform = @plat ";
        cmd.Parameters.AddWithValue("@plat", platform.Trim().ToUpperInvariant());
    }
    if (!string.IsNullOrWhiteSpace(sku) && !sku.Equals("ALL", StringComparison.OrdinalIgnoreCase))
    {
        sql += " AND t.platform_sku = @sku ";
        cmd.Parameters.AddWithValue("@sku", sku.Trim());
    }
    if (!string.IsNullOrWhiteSpace(txnType) && !txnType.Equals("ALL", StringComparison.OrdinalIgnoreCase))
    {
        sql += " AND t.txn_type = @tt ";
        cmd.Parameters.AddWithValue("@tt", txnType.Trim().ToUpperInvariant());
    }
    if (!string.IsNullOrWhiteSpace(search))
    {
        sql += @" AND (t.platform_sku LIKE @q OR t.external_order_id LIKE @q OR t.description LIKE @q
                       OR t.external_txn_id LIKE @q OR t.settlement_id LIKE @q OR t.txn_type LIKE @q
                       OR DATE_FORMAT(t.posted_at, '%Y-%m-%d') LIKE @q) ";
        cmd.Parameters.AddWithValue("@q", $"%{search.Trim()}%");
    }
    sql += " ORDER BY t.posted_at DESC, t.txn_id DESC LIMIT 1000; ";
    cmd.CommandText = sql;

    var rows = new List<object>();
    await using var rdr = await cmd.ExecuteReaderAsync();
    while (await rdr.ReadAsync())
    {
        var img = rdr.IsDBNull("direct_img") ? null : rdr.GetString("direct_img");
        rows.Add(new
        {
            txnId = rdr.GetUInt64("txn_id"),
            platform = rdr.GetString("platform"),
            externalTxnId = rdr.GetString("external_txn_id"),
            postedAt = rdr.GetDateTime("posted_at"),
            txnType = rdr.GetString("txn_type"),
            amount = rdr.GetDecimal("amount"),
            quantity = rdr.IsDBNull("quantity") ? 0 : rdr.GetInt32("quantity"),
            productSales = rdr.IsDBNull("product_sales") ? 0m : rdr.GetDecimal("product_sales"),
            shippingCredits = rdr.IsDBNull("shipping_credits") ? 0m : rdr.GetDecimal("shipping_credits"),
            sellingFees = rdr.IsDBNull("selling_fees") ? 0m : rdr.GetDecimal("selling_fees"),
            fbaFees = rdr.IsDBNull("fba_fees") ? 0m : rdr.GetDecimal("fba_fees"),
            otherFees = rdr.IsDBNull("other_fees") ? 0m : rdr.GetDecimal("other_fees"),
            platformSku = rdr.IsDBNull("platform_sku") ? "" : rdr.GetString("platform_sku"),
            externalOrderId = rdr.IsDBNull("external_order_id") ? "" : rdr.GetString("external_order_id"),
            settlementId = rdr.IsDBNull("settlement_id") ? "" : rdr.GetString("settlement_id"),
            description = rdr.IsDBNull("description") ? "" : rdr.GetString("description"),
            photoUrl = BuildPhotoUrl(img)
        });
    }
    return Results.Ok(rows);
});

app.MapPost("/api/transactions", async (TransactionRequest req) =>
{
    var platform = (req.Platform ?? "MANUAL").Trim().ToUpperInvariant();
    var txnType = (req.TxnType ?? "SALE").Trim().ToUpperInvariant();
    var postedAt = req.PostedAt ?? DateTime.Now;
    var orderId = req.ExternalOrderId?.Trim() ?? "";
    var sku = req.PlatformSku?.Trim() ?? "";

    await using var conn = new MySqlConnection(GetConnStr());
    await conn.OpenAsync();

    // Duplicate blocking unless allowDuplicate = true
    if (!req.AllowDuplicate)
    {
        await using var dupCmd = new MySqlCommand(@"
SELECT txn_id FROM transactions
WHERE platform = @p
  AND DATE(posted_at) = DATE(@dt)
  AND txn_type = @tt
  AND amount = @amt
  AND COALESCE(external_order_id, '') = @oid
  AND COALESCE(platform_sku, '') = @sku
LIMIT 1;", conn);
        dupCmd.Parameters.AddWithValue("@p", platform);
        dupCmd.Parameters.AddWithValue("@dt", postedAt);
        dupCmd.Parameters.AddWithValue("@tt", txnType);
        dupCmd.Parameters.AddWithValue("@amt", req.Amount);
        dupCmd.Parameters.AddWithValue("@oid", orderId);
        dupCmd.Parameters.AddWithValue("@sku", sku);
        var existingId = await dupCmd.ExecuteScalarAsync();
        if (existingId != null)
        {
            return Results.Conflict(new
            {
                isDuplicate = true,
                existingTxnId = Convert.ToUInt64(existingId),
                error = $"Duplicate transaction detected on {postedAt:yyyy-MM-dd} ({platform} {txnType} for {req.Amount:C})."
            });
        }
    }

    var extId = string.IsNullOrWhiteSpace(req.ExternalTxnId)
        ? $"MAN_{ComputeShortHash($"{platform}|{postedAt:yyyyMMddHHmmss}|{txnType}|{req.Amount}|{orderId}|{sku}|{Guid.NewGuid():N}")}"
        : req.ExternalTxnId.Trim();

    await using var cmd = new MySqlCommand(@"
INSERT INTO transactions
    (platform, external_txn_id, posted_at, txn_type, amount, quantity,
     product_sales, shipping_credits, selling_fees, fba_fees, other_fees,
     platform_sku, external_order_id, settlement_id, description)
VALUES
    (@platform, @extId, @postedAt, @txnType, @amount, @qty,
     @sales, @shipCred, @sellFees, @fbaFees, @otherFees,
     @sku, @orderId, @settleId, @desc);
SELECT LAST_INSERT_ID();", conn);
    cmd.Parameters.AddWithValue("@platform", platform);
    cmd.Parameters.AddWithValue("@extId", extId);
    cmd.Parameters.AddWithValue("@postedAt", postedAt);
    cmd.Parameters.AddWithValue("@txnType", txnType);
    cmd.Parameters.AddWithValue("@amount", req.Amount);
    cmd.Parameters.AddWithValue("@qty", req.Quantity);
    cmd.Parameters.AddWithValue("@sales", req.ProductSales);
    cmd.Parameters.AddWithValue("@shipCred", req.ShippingCredits);
    cmd.Parameters.AddWithValue("@sellFees", req.SellingFees);
    cmd.Parameters.AddWithValue("@fbaFees", req.FbaFees);
    cmd.Parameters.AddWithValue("@otherFees", req.OtherFees);
    cmd.Parameters.AddWithValue("@sku", string.IsNullOrWhiteSpace(sku) ? DBNull.Value : sku);
    cmd.Parameters.AddWithValue("@orderId", string.IsNullOrWhiteSpace(orderId) ? DBNull.Value : orderId);
    cmd.Parameters.AddWithValue("@settleId", (object?)req.SettlementId?.Trim() ?? DBNull.Value);
    cmd.Parameters.AddWithValue("@desc", req.Description?.Trim() ?? "");

    var id = Convert.ToUInt64(await cmd.ExecuteScalarAsync());
    return Results.Created($"/api/transactions/{id}", new { txnId = id });
});

app.MapPut("/api/transactions/{txnId:long}", async (long txnId, TransactionRequest req) =>
{
    await using var conn = new MySqlConnection(GetConnStr());
    await conn.OpenAsync();
    await using var cmd = new MySqlCommand(@"
UPDATE transactions
SET platform = COALESCE(NULLIF(@platform, ''), platform),
    posted_at = COALESCE(@postedAt, posted_at),
    txn_type = COALESCE(NULLIF(@txnType, ''), txn_type),
    amount = @amount,
    quantity = @qty,
    product_sales = @sales,
    shipping_credits = @shipCred,
    selling_fees = @sellFees,
    fba_fees = @fbaFees,
    other_fees = @otherFees,
    platform_sku = @sku,
    external_order_id = @orderId,
    settlement_id = @settleId,
    description = @desc
WHERE txn_id = @id;", conn);
    cmd.Parameters.AddWithValue("@id", txnId);
    cmd.Parameters.AddWithValue("@platform", (object?)req.Platform?.Trim().ToUpperInvariant() ?? DBNull.Value);
    cmd.Parameters.AddWithValue("@postedAt", (object?)req.PostedAt ?? DBNull.Value);
    cmd.Parameters.AddWithValue("@txnType", (object?)req.TxnType?.Trim().ToUpperInvariant() ?? DBNull.Value);
    cmd.Parameters.AddWithValue("@amount", req.Amount);
    cmd.Parameters.AddWithValue("@qty", req.Quantity);
    cmd.Parameters.AddWithValue("@sales", req.ProductSales);
    cmd.Parameters.AddWithValue("@shipCred", req.ShippingCredits);
    cmd.Parameters.AddWithValue("@sellFees", req.SellingFees);
    cmd.Parameters.AddWithValue("@fbaFees", req.FbaFees);
    cmd.Parameters.AddWithValue("@otherFees", req.OtherFees);
    cmd.Parameters.AddWithValue("@sku", string.IsNullOrWhiteSpace(req.PlatformSku) ? DBNull.Value : req.PlatformSku.Trim());
    cmd.Parameters.AddWithValue("@orderId", string.IsNullOrWhiteSpace(req.ExternalOrderId) ? DBNull.Value : req.ExternalOrderId.Trim());
    cmd.Parameters.AddWithValue("@settleId", string.IsNullOrWhiteSpace(req.SettlementId) ? DBNull.Value : req.SettlementId.Trim());
    cmd.Parameters.AddWithValue("@desc", req.Description?.Trim() ?? "");

    var affected = await cmd.ExecuteNonQueryAsync();
    return affected == 0 ? Results.NotFound() : Results.Ok(new { ok = true, txnId });
});

app.MapDelete("/api/transactions/{txnId:long}", async (long txnId) =>
{
    await using var conn = new MySqlConnection(GetConnStr());
    await conn.OpenAsync();
    await using var cmd = new MySqlCommand("DELETE FROM transactions WHERE txn_id = @id;", conn);
    cmd.Parameters.AddWithValue("@id", txnId);
    var affected = await cmd.ExecuteNonQueryAsync();
    return affected == 0 ? Results.NotFound() : Results.Ok(new { ok = true });
});

// ---------------------------------------------------------------------------
// CSV / TSV Import (Auto-Detect Walmart/eBay/Veeqo/Amazon + Preview/DryRun +
//                   Auto-Create SKUs + Invalid Row Viewer + Content Hash Dedup)
// ---------------------------------------------------------------------------
app.MapPost("/api/import/csv", async (CsvImportRequest req) =>
{
    if (string.IsNullOrWhiteSpace(req.Content))
        return Results.BadRequest(new { error = "CSV/TSV content is empty." });

    var rawLines = req.Content.Replace("\r\n", "\n").Replace("\r", "\n").Split('\n');
    int skippedMetaRows = 0;

    // Find first non-empty header line (skip Walmart metadata row AND Amazon Custom Unified Transaction 9-line preamble)
    int headerIdx = -1;
    for (int i = 0; i < rawLines.Length; i++)
    {
        var line = rawLines[i].Trim().TrimStart('\uFEFF');
        if (string.IsNullOrEmpty(line)) continue;
        var unq = line.TrimStart('"');
        if (line.StartsWith("Number of Lines in file", StringComparison.OrdinalIgnoreCase)
            || unq.StartsWith("Includes Amazon Marketplace", StringComparison.OrdinalIgnoreCase)
            || unq.StartsWith("All amounts in USD", StringComparison.OrdinalIgnoreCase)
            || unq.StartsWith("Definitions:", StringComparison.OrdinalIgnoreCase)
            || unq.StartsWith("date/time:", StringComparison.OrdinalIgnoreCase)
            || unq.StartsWith("Sales tax collected:", StringComparison.OrdinalIgnoreCase)
            || unq.StartsWith("Selling fees:", StringComparison.OrdinalIgnoreCase)
            || unq.StartsWith("Other transaction fees:", StringComparison.OrdinalIgnoreCase)
            || unq.StartsWith("Other:", StringComparison.OrdinalIgnoreCase)
            || unq.StartsWith("Note:", StringComparison.OrdinalIgnoreCase))
        {
            skippedMetaRows++;
            continue;
        }
        headerIdx = i;
        break;
    }

    if (headerIdx < 0)
        return Results.BadRequest(new { error = "No header row found in uploaded file." });

    var headerLine = rawLines[headerIdx];
    var delimiter = req.Delimiter == "\t" || headerLine.Contains('\t') ? '\t' : ',';
    var headers = SplitDelimitedLine(headerLine, delimiter).Select(h => h.Trim().ToLowerInvariant()).ToList();

    // Auto-detect format from headers
    string detectedFormat = DetectFormat(headers, req.Platform);

    int FindCol(params string[] names)
    {
        foreach (var n in names)
        {
            var idx = headers.FindIndex(h => h == n);
            if (idx >= 0) return idx;
        }
        foreach (var n in names)
        {
            var idx = headers.FindIndex(h => h.Contains(n));
            if (idx >= 0) return idx;
        }
        return -1;
    }

    int cDate = FindCol("transaction posted timestamp", "posted_at", "date/time", "transaction creation date", "shipped_at", "created_at", "shipped date", "order date", "date");
    int cExtId = FindCol("transaction id", "external_txn_id", "tracking number", "tracking #", "payout id", "settlement id", "id");
    int cType = FindCol("transaction type", "txn_type", "type");
    int cAmtType = FindCol("amount type", "amount_type");
    int cSku = FindCol("partner sku", "platform_sku", "custom label", "sku", "msku", "item sku");
    int cTitle = FindCol("partner item name", "item title", "description", "title", "product name", "line item title");
    int cOrderId = FindCol("purchase order #", "customer order #", "order number", "order id", "external_order_id", "order #", "number");
    int cSettleId = FindCol("settlement id", "payout id", "settlement_id");
    int cQty = FindCol("ship qty", "quantity", "qty");
    int cAmount = FindCol("amount", "net amount", "total", "label cost", "total price", "shipping cost");
    int cSales = FindCol("product sales", "product_sales", "item subtotal", "gross sales");
    int cShipCred = FindCol("shipping credits", "shipping_credits", "shipping and handling");
    int cSellFees = FindCol("selling fees", "selling_fees", "commission", "final value fee");
    int cFbaFees = FindCol("fba fees", "fba_fees");
    int cOtherTxnFees = FindCol("other transaction fees");
    int cOtherFees = headers.FindIndex(h => h == "other" || h == "other_fees");
    int cProdTax = FindCol("product sales tax");
    int cWithheldTax = FindCol("marketplace withheld tax");
    int cStatus = FindCol("transaction status", "txn_status", "status");
    int cReleaseDate = FindCol("transaction release date", "release_date");
    int cFulfillment = FindCol("fulfillment");
    int cShipState = FindCol("order state", "ship_state");
    int cStore = FindCol("store");
    int cTracking = FindCol("tracking number", "tracking");

    await using var conn = new MySqlConnection(GetConnStr());
    await conn.OpenAsync();

    // Load existing SKU codes so we can preview/auto-create new SKUs accurately
    var existingSkus = new Dictionary<string, ulong>(StringComparer.OrdinalIgnoreCase);
    await using (var sCmd = new MySqlCommand("SELECT sku_id, sku_code FROM internal_skus;", conn))
    await using (var rdr = await sCmd.ExecuteReaderAsync())
    {
        while (await rdr.ReadAsync())
            existingSkus[rdr.GetString("sku_code")] = rdr.GetUInt64("sku_id");
    }

    var newSkusMap = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
    var parsedRows = new List<ParsedImportRow>();
    var invalidRows = new List<object>();

    for (int i = headerIdx + 1; i < rawLines.Length; i++)
    {
        var raw = rawLines[i];
        if (string.IsNullOrWhiteSpace(raw)) continue;
        if (raw.TrimStart().StartsWith("Number of Lines in file", StringComparison.OrdinalIgnoreCase))
        {
            skippedMetaRows++;
            continue;
        }

        var cols = SplitDelimitedLine(raw, delimiter);
        string GetVal(int idx) => idx >= 0 && idx < cols.Count ? cols[idx].Trim() : "";

        try
        {
            var rawType = GetVal(cType);
            var amtType = GetVal(cAmtType);
            var desc = GetVal(cTitle);
            var orderId = GetVal(cOrderId);
            var tracking = GetVal(cTracking);
            var skuCode = GetVal(cSku);
            var settleId = GetVal(cSettleId);

            // Smart Walmart PaymentSummary handling
            if (detectedFormat == "WALMART" && rawType.Equals("PaymentSummary", StringComparison.OrdinalIgnoreCase))
            {
                skippedMetaRows++;
                continue;
            }

            var dateStr = Regex.Replace(GetVal(cDate), @"\s+(PDT|PST|EDT|EST|CDT|CST|MDT|MST|UTC)$", "", RegexOptions.IgnoreCase).Trim();
            if (!DateTime.TryParse(dateStr, CultureInfo.InvariantCulture, DateTimeStyles.AllowWhiteSpaces, out var postedAt))
            {
                if (!DateTime.TryParse(dateStr, out postedAt))
                {
                    if (invalidRows.Count < 200)
                        invalidRows.Add(new { line = i + 1, reason = $"Invalid/missing date: '{dateStr}'", raw = raw.Length > 220 ? raw[..220] + "…" : raw });
                    continue;
                }
            }

            string rowPlatform = detectedFormat;
            if (detectedFormat == "VEEQO")
            {
                var store = GetVal(cStore);
                var cleanOid = orderId.StartsWith("#RS-", StringComparison.OrdinalIgnoreCase) ? orderId[4..] : orderId;
                if (Regex.IsMatch(cleanOid, @"^\d{2}-\d{5}-\d{5}$")) rowPlatform = "EBAY";
                else if (store.Contains("Walmart", StringComparison.OrdinalIgnoreCase)) rowPlatform = "WALMART";
                else if (store.Equals("Phone", StringComparison.OrdinalIgnoreCase) || store.Equals("Reship", StringComparison.OrdinalIgnoreCase)
                         || orderId.StartsWith("#P-", StringComparison.OrdinalIgnoreCase) || orderId.StartsWith("#RS-P-", StringComparison.OrdinalIgnoreCase))
                    rowPlatform = "OTHER";
                else rowPlatform = "AMAZON";
            }

            // Normalize transaction type
            string txnType = "OTHER";
            var rtUp = rawType.ToUpperInvariant();
            var atUp = amtType.ToUpperInvariant();

            if (detectedFormat == "VEEQO")
            {
                txnType = "SHIPPING_LABEL";
            }
            else if (detectedFormat == "WALMART")
            {
                if (rtUp == "SALE" && atUp.Contains("PRODUCT PRICE")) txnType = "SALE";
                else if (rtUp == "SALE" && atUp.Contains("COMMISSION")) txnType = "REFERRAL_FEE";
                else if (rtUp == "SALE" && atUp.Contains("PRODUCT TAX WITHHELD")) txnType = "TAX_WITHHELD";
                else if (rtUp == "SALE" && atUp.Contains("PRODUCT TAX")) txnType = "PRODUCT_TAX";
                else if (rtUp.Contains("REFUND")) txnType = "REFUND";
                else if (rtUp.Contains("RESERVE")) txnType = "RESERVE";
                else if (rtUp.Contains("ADJUST")) txnType = "ADJUSTMENT";
                else txnType = string.IsNullOrWhiteSpace(rtUp) ? "SALE" : Regex.Replace(rtUp, @"\s+", "_");
            }
            else
            {
                if (rtUp == "TRANSFER" || rtUp.Contains("DISBURSEMENT") || rtUp.Contains("PAYOUT")) txnType = "PAYOUT";
                else if (rtUp.Contains("REFUND") || rtUp.Contains("RETURN")) txnType = "REFUND";
                else if (rtUp.Contains("FBA")) txnType = "FBA_FEE";
                else if (rtUp.Contains("SAFE-T") || rtUp.Contains("SAFET")) txnType = "SAFET_CLAIM";
                else if (rtUp.Contains("SERVICE FEE") || rtUp.Contains("ADJUSTMENT") || rtUp.Contains("FEE")) txnType = "OTHER_FEE";
                else if (rtUp.Contains("SHIP") || rtUp.Contains("LABEL")) txnType = "SHIPPING_LABEL";
                else if (rtUp.Contains("ORDER") || rtUp.Contains("SALE") || string.IsNullOrWhiteSpace(rtUp)) txnType = "SALE";
                else txnType = Regex.Replace(rtUp, @"\s+", "_");
            }

            var rawAmt = ParseDecimal(GetVal(cAmount));
            var sales = ParseDecimal(GetVal(cSales));
            var shipCred = ParseDecimal(GetVal(cShipCred));
            var sellFees = ParseDecimal(GetVal(cSellFees));
            var fbaFees = ParseDecimal(GetVal(cFbaFees));
            var otherFees = ParseDecimal(GetVal(cOtherFees)) + ParseDecimal(GetVal(cOtherTxnFees));
            var salesTax = ParseDecimal(GetVal(cProdTax)) + ParseDecimal(GetVal(cWithheldTax));
            var txnStatus = GetVal(cStatus);
            if (string.IsNullOrWhiteSpace(txnStatus)) txnStatus = null;
            DateTime? releaseDate = null;
            var relStr = Regex.Replace(GetVal(cReleaseDate), @"\s+(PDT|PST|EDT|EST|CDT|CST|MDT|MST|UTC)$", "", RegexOptions.IgnoreCase).Trim();
            if (!string.IsNullOrWhiteSpace(relStr) && DateTime.TryParse(relStr, CultureInfo.InvariantCulture, DateTimeStyles.AllowWhiteSpaces, out var relTmp))
                releaseDate = relTmp;
            var fulfillment = string.IsNullOrWhiteSpace(GetVal(cFulfillment)) ? null : GetVal(cFulfillment);
            var shipState = string.IsNullOrWhiteSpace(GetVal(cShipState)) ? null : GetVal(cShipState);

            // For Veeqo shipping labels, ensure negative cost convention
            var finalAmount = detectedFormat == "VEEQO" ? -Math.Abs(rawAmt) : rawAmt;
            if (detectedFormat == "WALMART" && txnType == "SALE" && sales == 0) sales = rawAmt;

            // Walmart Ship Qty repeats on fee/tax sub-rows: strictly count units only on Sale + Product Price
            int qty = 0;
            if (detectedFormat == "WALMART")
                qty = (rtUp == "SALE" && atUp.Contains("PRODUCT PRICE")) ? ParseInt(GetVal(cQty), 1) : 0;
            else if (txnType == "SALE")
                qty = ParseInt(GetVal(cQty), 1);

            if (string.IsNullOrWhiteSpace(desc) && !string.IsNullOrWhiteSpace(amtType))
                desc = $"{rawType} - {amtType}";

            // Deterministic content-based external_txn_id (prevents duplicate imports across overlapping files)
            var strongId = !string.IsNullOrWhiteSpace(tracking) ? tracking : GetVal(cExtId);
            var hashInput = $"{rowPlatform}|{orderId}|{strongId}|{postedAt:yyyy-MM-dd}|{txnType}|{finalAmount:0.00}|{skuCode}|{amtType}";
            var extTxnId = detectedFormat == "VEEQO" && !string.IsNullOrWhiteSpace(tracking)
                ? $"VEEQO_{tracking}"
                : $"{detectedFormat}_{ComputeShortHash(hashInput)}";

            if (!string.IsNullOrWhiteSpace(skuCode) && !existingSkus.ContainsKey(skuCode) && !newSkusMap.ContainsKey(skuCode))
            {
                newSkusMap[skuCode] = string.IsNullOrWhiteSpace(desc) ? skuCode : desc;
            }

            parsedRows.Add(new ParsedImportRow(
                rowPlatform, extTxnId, postedAt, txnType, finalAmount, qty,
                sales, shipCred, sellFees, fbaFees, otherFees,
                skuCode, orderId, settleId, desc,
                salesTax, txnStatus, releaseDate, fulfillment, shipState
            ));
        }
        catch (Exception ex)
        {
            if (invalidRows.Count < 200)
                invalidRows.Add(new { line = i + 1, reason = ex.Message, raw = raw.Length > 220 ? raw[..220] + "…" : raw });
        }
    }

    // Check duplicates against DB for preview
    int duplicateCount = 0;
    if (req.DryRun)
    {
        foreach (var pr in parsedRows)
        {
            await using var chk = new MySqlCommand(@"
SELECT 1 FROM transactions
WHERE platform = @p
  AND (
    (external_txn_id = @eid AND txn_type = @tt)
    OR (posted_at = @dt AND txn_type = @tt AND ABS(amount - @amt) < 0.005
        AND COALESCE(external_order_id, '') = COALESCE(@oid, '')
        AND COALESCE(settlement_id, '') = COALESCE(@sid, ''))
  )
LIMIT 1;", conn);
            chk.Parameters.AddWithValue("@p", pr.Platform);
            chk.Parameters.AddWithValue("@eid", pr.ExternalTxnId);
            chk.Parameters.AddWithValue("@tt", pr.TxnType);
            chk.Parameters.AddWithValue("@dt", pr.PostedAt);
            chk.Parameters.AddWithValue("@amt", pr.Amount);
            chk.Parameters.AddWithValue("@oid", pr.ExternalOrderId);
            chk.Parameters.AddWithValue("@sid", pr.SettlementId);
            if (await chk.ExecuteScalarAsync() != null) duplicateCount++;
        }

        return Results.Ok(new
        {
            ok = true,
            dryRun = true,
            detectedFormat,
            totalRows = parsedRows.Count + invalidRows.Count,
            validCount = parsedRows.Count,
            duplicateCount,
            insertedCount = 0,
            newSkuCount = req.AutoCreateSkus ? newSkusMap.Count : 0,
            newSkus = req.AutoCreateSkus ? newSkusMap.Select(kv => (object)new { skuCode = kv.Key, title = kv.Value }).Take(100).ToList() : new List<object>(),
            skippedMetaRows,
            invalidCount = invalidRows.Count,
            invalidRows
        });
    }

    // Commit import inside a transaction
    int insertedCount = 0, createdSkuCount = 0;
    await using var tx = await conn.BeginTransactionAsync();

    if (req.AutoCreateSkus)
    {
        foreach (var kv in newSkusMap)
        {
            await using var insSku = new MySqlCommand(@"
INSERT INTO internal_skus (sku_code, title)
SELECT @c, @t
WHERE NOT EXISTS (SELECT 1 FROM internal_skus WHERE sku_code = @c);", conn, tx);
            insSku.Parameters.AddWithValue("@c", kv.Key);
            insSku.Parameters.AddWithValue("@t", kv.Value.Length > 255 ? kv.Value[..255] : kv.Value);
            var aff = await insSku.ExecuteNonQueryAsync();
            if (aff > 0) createdSkuCount++;
        }

        // Refresh sku lookup
        existingSkus.Clear();
        await using var sCmd2 = new MySqlCommand("SELECT sku_id, sku_code FROM internal_skus;", conn, tx);
        await using var rdr2 = await sCmd2.ExecuteReaderAsync();
        while (await rdr2.ReadAsync())
            existingSkus[rdr2.GetString("sku_code")] = rdr2.GetUInt64("sku_id");
    }

    // Preload Master SKU / bundle mappings per (platform, platform_sku)
    var bundleMap = new Dictionary<string, List<(ulong SkuId, int ComponentQty)>>(StringComparer.OrdinalIgnoreCase);
    if (req.SyncMovements)
    {
        await using var bCmd = new MySqlCommand(@"
SELECT UPPER(ml.platform) AS plat, ml.platform_sku, lbi.sku_id, lbi.component_qty
FROM marketplace_listings ml
JOIN listing_bundle_items lbi ON lbi.listing_id = ml.listing_id
WHERE lbi.component_qty > 0;", conn, tx);
        await using var bRdr = await bCmd.ExecuteReaderAsync();
        while (await bRdr.ReadAsync())
        {
            var plat = bRdr.GetString("plat");
            var pSku = bRdr.IsDBNull("platform_sku") ? "" : bRdr.GetString("platform_sku").Trim();
            if (string.IsNullOrEmpty(pSku)) continue;
            var key = $"{plat}\u001f{pSku}";
            if (!bundleMap.TryGetValue(key, out var list))
            {
                list = new List<(ulong, int)>();
                bundleMap[key] = list;
            }
            list.Add((bRdr.GetUInt64("sku_id"), bRdr.GetInt32("component_qty")));
        }
    }

    int fifoMovementsCreated = 0;
    int shortageUnits = 0;

    async Task DeductFifoAsync(ulong skuId, int neededQty, string movType, DateTime postedAt)
    {
        int remaining = neededQty;
        var lotsToConsume = new List<(ulong LotId, int QtyRemaining, decimal UnitCost)>();
        await using (var lotCmd = new MySqlCommand(@"
SELECT lot_id, qty_remaining, COALESCE(unit_cost, 0) AS unit_cost
FROM inventory_lots
WHERE sku_id = @sid AND qty_remaining > 0
ORDER BY received_at ASC, lot_id ASC
FOR UPDATE;", conn, tx))
        {
            lotCmd.Parameters.AddWithValue("@sid", skuId);
            await using var lr = await lotCmd.ExecuteReaderAsync();
            while (await lr.ReadAsync())
            {
                lotsToConsume.Add((lr.GetUInt64("lot_id"), lr.GetInt32("qty_remaining"), lr.GetDecimal("unit_cost")));
            }
        }

        foreach (var lot in lotsToConsume)
        {
            if (remaining <= 0) break;
            int take = Math.Min(remaining, lot.QtyRemaining);
            await using (var updLot = new MySqlCommand(
                "UPDATE inventory_lots SET qty_remaining = qty_remaining - @take WHERE lot_id = @lotId;", conn, tx))
            {
                updLot.Parameters.AddWithValue("@take", take);
                updLot.Parameters.AddWithValue("@lotId", lot.LotId);
                await updLot.ExecuteNonQueryAsync();
            }

            await using (var insMov = new MySqlCommand(@"
INSERT INTO inventory_movements (sku_id, movement_type, qty_delta, unit_cost, created_at)
VALUES (@sid, @movType, @delta, @unitCost, @dt);", conn, tx))
            {
                insMov.Parameters.AddWithValue("@sid", skuId);
                insMov.Parameters.AddWithValue("@movType", movType);
                insMov.Parameters.AddWithValue("@delta", -take);
                insMov.Parameters.AddWithValue("@unitCost", lot.UnitCost);
                insMov.Parameters.AddWithValue("@dt", postedAt);
                await insMov.ExecuteNonQueryAsync();
            }

            fifoMovementsCreated++;
            remaining -= take;
        }

        if (remaining > 0)
        {
            decimal fallbackCost = 0m;
            await using (var fbCmd = new MySqlCommand(@"
SELECT COALESCE(unit_cost, 0)
FROM inventory_lots
WHERE sku_id = @sid
ORDER BY received_at DESC, lot_id DESC
LIMIT 1;", conn, tx))
            {
                fbCmd.Parameters.AddWithValue("@sid", skuId);
                var obj = await fbCmd.ExecuteScalarAsync();
                if (obj != null && obj != DBNull.Value)
                    fallbackCost = Convert.ToDecimal(obj);
            }

            await using (var insMov = new MySqlCommand(@"
INSERT INTO inventory_movements (sku_id, movement_type, qty_delta, unit_cost, created_at)
VALUES (@sid, @movType, @delta, @unitCost, @dt);", conn, tx))
            {
                insMov.Parameters.AddWithValue("@sid", skuId);
                insMov.Parameters.AddWithValue("@movType", movType);
                insMov.Parameters.AddWithValue("@delta", -remaining);
                insMov.Parameters.AddWithValue("@unitCost", fallbackCost);
                insMov.Parameters.AddWithValue("@dt", postedAt);
                await insMov.ExecuteNonQueryAsync();
            }

            fifoMovementsCreated++;
            shortageUnits += remaining;
        }
    }

    foreach (var pr in parsedRows)
    {
        await using var existsCmd = new MySqlCommand(@"
SELECT 1 FROM transactions
WHERE platform = @p
  AND (
    (external_txn_id = @eid AND txn_type = @tt)
    OR (posted_at = @dt AND txn_type = @tt AND ABS(amount - @amt) < 0.005
        AND COALESCE(external_order_id, '') = COALESCE(@oid, '')
        AND COALESCE(settlement_id, '') = COALESCE(@sid, ''))
  )
LIMIT 1;", conn, tx);
        existsCmd.Parameters.AddWithValue("@p", pr.Platform);
        existsCmd.Parameters.AddWithValue("@eid", pr.ExternalTxnId);
        existsCmd.Parameters.AddWithValue("@tt", pr.TxnType);
        existsCmd.Parameters.AddWithValue("@dt", pr.PostedAt);
        existsCmd.Parameters.AddWithValue("@amt", pr.Amount);
        existsCmd.Parameters.AddWithValue("@oid", pr.ExternalOrderId);
        existsCmd.Parameters.AddWithValue("@sid", pr.SettlementId);
        if (await existsCmd.ExecuteScalarAsync() != null)
        {
            duplicateCount++;
            continue;
        }

        await using var insTxn = new MySqlCommand(@"
INSERT IGNORE INTO transactions
    (platform, external_txn_id, posted_at, txn_type, amount, quantity,
     product_sales, shipping_credits, selling_fees, fba_fees, other_fees, sales_tax,
     platform_sku, external_order_id, settlement_id, description,
     txn_status, release_date, fulfillment, ship_state)
VALUES
    (@platform, @extId, @postedAt, @txnType, @amount, @qty,
     @sales, @shipCred, @sellFees, @fbaFees, @otherFees, @salesTax,
     @sku, @orderId, @settleId, @desc,
     @txnStatus, @releaseDate, @fulfillment, @shipState);", conn, tx);
        insTxn.Parameters.AddWithValue("@platform", pr.Platform);
        insTxn.Parameters.AddWithValue("@extId", pr.ExternalTxnId);
        insTxn.Parameters.AddWithValue("@postedAt", pr.PostedAt);
        insTxn.Parameters.AddWithValue("@txnType", pr.TxnType);
        insTxn.Parameters.AddWithValue("@amount", pr.Amount);
        insTxn.Parameters.AddWithValue("@qty", pr.Qty);
        insTxn.Parameters.AddWithValue("@sales", pr.ProductSales);
        insTxn.Parameters.AddWithValue("@shipCred", pr.ShippingCredits);
        insTxn.Parameters.AddWithValue("@sellFees", pr.SellingFees);
        insTxn.Parameters.AddWithValue("@fbaFees", pr.FbaFees);
        insTxn.Parameters.AddWithValue("@otherFees", pr.OtherFees);
        insTxn.Parameters.AddWithValue("@salesTax", pr.SalesTax);
        insTxn.Parameters.AddWithValue("@sku", string.IsNullOrWhiteSpace(pr.PlatformSku) ? DBNull.Value : pr.PlatformSku);
        insTxn.Parameters.AddWithValue("@orderId", string.IsNullOrWhiteSpace(pr.ExternalOrderId) ? DBNull.Value : pr.ExternalOrderId);
        insTxn.Parameters.AddWithValue("@settleId", string.IsNullOrWhiteSpace(pr.SettlementId) ? DBNull.Value : pr.SettlementId);
        insTxn.Parameters.AddWithValue("@desc", pr.Description);
        insTxn.Parameters.AddWithValue("@txnStatus", (object?)pr.TxnStatus ?? DBNull.Value);
        insTxn.Parameters.AddWithValue("@releaseDate", (object?)pr.ReleaseDate ?? DBNull.Value);
        insTxn.Parameters.AddWithValue("@fulfillment", (object?)pr.Fulfillment ?? DBNull.Value);
        insTxn.Parameters.AddWithValue("@shipState", (object?)pr.ShipState ?? DBNull.Value);

        var aff = await insTxn.ExecuteNonQueryAsync();
        if (aff > 0)
        {
            insertedCount++;
            if (req.SyncMovements && pr.TxnType == "SALE" && pr.Qty > 0 && !string.IsNullOrWhiteSpace(pr.PlatformSku))
            {
                var pSkuTrim = pr.PlatformSku.Trim();
                var mapKey = $"{pr.Platform.ToUpperInvariant()}\u001f{pSkuTrim}";
                if (bundleMap.TryGetValue(mapKey, out var comps) && comps.Count > 0)
                {
                    foreach (var comp in comps)
                    {
                        var needed = pr.Qty * comp.ComponentQty;
                        var movType = (comps.Count > 1 || comp.ComponentQty > 1) ? "BUNDLE_OUT" : "SALE";
                        await DeductFifoAsync(comp.SkuId, needed, movType, pr.PostedAt);
                    }
                }
                else if (existingSkus.TryGetValue(pSkuTrim, out var directSkuId))
                {
                    await DeductFifoAsync(directSkuId, pr.Qty, "SALE", pr.PostedAt);
                }
            }
        }
        else
        {
            duplicateCount++;
        }
    }

    // Backfill NULL platform_sku on Walmart Veeqo shipping rows joined to SALE rows
    await using (var backfill = new MySqlCommand(@"
UPDATE transactions sh
JOIN transactions sa
  ON sa.platform = sh.platform
 AND sa.external_order_id = sh.external_order_id
 AND sa.txn_type = 'SALE'
 AND NULLIF(TRIM(sa.platform_sku), '') IS NOT NULL
SET sh.platform_sku = sa.platform_sku
WHERE sh.txn_type = 'SHIPPING_LABEL'
  AND (sh.platform_sku IS NULL OR TRIM(sh.platform_sku) = '')
  AND sh.external_order_id IS NOT NULL;", conn, tx))
    {
        await backfill.ExecuteNonQueryAsync();
    }

    await tx.CommitAsync();

    return Results.Ok(new
    {
        ok = true,
        dryRun = false,
        detectedFormat,
        totalRows = parsedRows.Count + invalidRows.Count,
        validCount = parsedRows.Count,
        duplicateCount,
        insertedCount,
        newSkuCount = createdSkuCount,
        fifoMovementsCreated,
        shortageUnits,
        skippedMetaRows,
        invalidCount = invalidRows.Count,
        invalidRows
    });
});

// ---------------------------------------------------------------------------
// Settlements (GET /api/settlements?platform=...)
// ---------------------------------------------------------------------------
app.MapGet("/api/settlements", async (string? platform) =>
{
    await using var conn = new MySqlConnection(GetConnStr());
    await conn.OpenAsync();

    var sql = @"
SELECT
    UPPER(t.platform) AS plat,
    TRIM(t.settlement_id) AS sid,
    MIN(DATE(t.posted_at)) AS min_dt,
    MAX(DATE(t.posted_at)) AS max_dt,
    SUM(CASE WHEN t.txn_type NOT IN ('PAYOUT','TRANSFER','DISBURSEMENT') THEN 1 ELSE 0 END) AS txn_count,
    COALESCE(SUM(CASE WHEN t.txn_type NOT IN ('PAYOUT','TRANSFER','DISBURSEMENT') THEN t.amount ELSE 0 END), 0) AS net_amount,
    COALESCE((
        SELECT SUM(v.amount)
        FROM transactions v
        WHERE v.txn_type = 'SHIPPING_LABEL'
          AND COALESCE(v.external_txn_id, '') LIKE 'VEEQO_%'
          AND COALESCE(TRIM(v.settlement_id), '') = ''
          AND UPPER(v.platform) = UPPER(t.platform)
          AND v.external_order_id IN (
              SELECT DISTINCT s2.external_order_id
              FROM transactions s2
              WHERE TRIM(s2.settlement_id) = TRIM(t.settlement_id)
                AND UPPER(s2.platform) = UPPER(t.platform)
                AND s2.txn_type = 'SALE'
                AND s2.external_order_id IS NOT NULL
                AND TRIM(s2.external_order_id) <> ''
          )
    ), 0) AS veeqo_shipping
FROM transactions t
WHERE t.settlement_id IS NOT NULL
  AND TRIM(t.settlement_id) <> ''
  AND COALESCE(t.external_txn_id, '') NOT LIKE 'EBAY_SUP_%'
  AND COALESCE(t.external_txn_id, '') NOT LIKE 'AMZ_SUP_%'
";
    await using var cmd = new MySqlCommand { Connection = conn };
    if (!string.IsNullOrWhiteSpace(platform)
        && !platform.Equals("ALL", StringComparison.OrdinalIgnoreCase)
        && !platform.Equals("VEEQO", StringComparison.OrdinalIgnoreCase))
    {
        sql += " AND UPPER(t.platform) = @sPlat ";
        cmd.Parameters.AddWithValue("@sPlat", platform.Trim().ToUpperInvariant());
    }
    sql += @"
GROUP BY UPPER(t.platform), TRIM(t.settlement_id)
ORDER BY MAX(t.posted_at) DESC, TRIM(t.settlement_id) DESC;";
    cmd.CommandText = sql;

    var rows = new List<object>();
    await using var rdr = await cmd.ExecuteReaderAsync();
    while (await rdr.ReadAsync())
    {
        var plat = rdr.IsDBNull("plat") ? "" : rdr.GetString("plat");
        var sid = rdr.IsDBNull("sid") ? "" : rdr.GetString("sid");
        var minD = rdr.IsDBNull("min_dt") ? "" : rdr.GetDateTime("min_dt").ToString("yyyy-MM-dd");
        var maxD = rdr.IsDBNull("max_dt") ? "" : rdr.GetDateTime("max_dt").ToString("yyyy-MM-dd");
        var cnt = rdr.IsDBNull("txn_count") ? 0 : rdr.GetInt32("txn_count");
        var net = rdr.IsDBNull("net_amount") ? 0m : rdr.GetDecimal("net_amount");
        var veeqo = rdr.IsDBNull("veeqo_shipping") ? 0m : rdr.GetDecimal("veeqo_shipping");
        rows.Add(new
        {
            platform = plat,
            settlementId = sid,
            minDate = minD,
            maxDate = maxD,
            periodLabel = $"{minD} to {maxD}",
            txnCount = cnt,
            netAmount = net,
            veeqoShipping = veeqo,
            netAfterVeeqo = net + veeqo
        });
    }
    return Results.Ok(rows);
});

// ---------------------------------------------------------------------------
// P&L Reconciliation (Settlement Details + Unified Ledger + By SKU + By Platform + Expenses Breakdown)
// ---------------------------------------------------------------------------
app.MapGet("/api/pnl", async (string? startDate, string? endDate, string? platform, string? sku, string? txnType, string? search, string? settlementId, string? statusFilter) =>
{
    var sd = DateTime.TryParse(startDate, out var sTmp) ? sTmp.Date : new DateTime(DateTime.Today.Year, DateTime.Today.Month, 1);
    var ed = DateTime.TryParse(endDate, out var eTmp) ? eTmp.Date : DateTime.Today;

    await using var conn = new MySqlConnection(GetConnStr());
    await conn.OpenAsync();

    var activeSettleId = settlementId?.Trim();
    object? selectedSettlement = null;
    bool hasSettlement = !string.IsNullOrWhiteSpace(activeSettleId);

    if (hasSettlement)
    {
        string sPlat = "", sId = activeSettleId!;
        DateTime sMin = sd, sMax = ed;
        int sCnt = 0;
        decimal sNet = 0m, sSales = 0m, sRefunds = 0m, sRefundedSales = 0m, sRefundedExp = 0m, sExpenses = 0m, sVeeqo = 0m;
        decimal sProdCharges = 0m, sShipCredits = 0m, sOtherCredits = 0m, sFbaFees = 0m, sAmzShipping = 0m, sAmzFees = 0m, sOtherExpenses = 0m;
        bool foundSm = false;

        await using (var smCmd = new MySqlCommand(@"
SELECT
    UPPER(t.platform) AS s_plat,
    TRIM(t.settlement_id) AS s_id,
    MIN(DATE(t.posted_at)) AS s_min,
    MAX(DATE(t.posted_at)) AS s_max,
    SUM(CASE WHEN t.txn_type NOT IN ('PAYOUT','TRANSFER','DISBURSEMENT') THEN 1 ELSE 0 END) AS s_cnt,
    COALESCE(SUM(CASE WHEN t.txn_type NOT IN ('PAYOUT','TRANSFER','DISBURSEMENT') THEN t.amount ELSE 0 END), 0) AS s_net,
    COALESCE(SUM(CASE WHEN t.txn_type = 'SALE' THEN COALESCE(t.product_sales, 0) + COALESCE(t.shipping_credits, 0)
                      WHEN t.txn_type IN ('SAFET_CLAIM','SAFE_T_CLAIM') AND t.amount > 0 THEN t.amount
                      ELSE 0 END), 0) AS s_sales,
    COALESCE(SUM(CASE WHEN t.txn_type IN ('REFUND','RETURN') THEN t.amount ELSE 0 END), 0) AS s_refunds,
    COALESCE(SUM(CASE WHEN t.txn_type IN ('REFUND','RETURN') THEN COALESCE(t.product_sales, 0) + COALESCE(t.shipping_credits, 0) ELSE 0 END), 0) AS s_ref_sales,
    COALESCE(SUM(CASE WHEN t.txn_type IN ('REFUND','RETURN') THEN COALESCE(t.selling_fees, 0) + COALESCE(t.fba_fees, 0) + COALESCE(t.other_fees, 0) ELSE 0 END), 0) AS s_ref_exp,
    COALESCE(SUM(CASE WHEN t.txn_type = 'SALE' THEN COALESCE(t.selling_fees, 0) + COALESCE(t.fba_fees, 0) + COALESCE(t.other_fees, 0)
                      WHEN t.txn_type IN ('FBA_FEE','REFERRAL_FEE','OTHER_FEE','PACKING_FEE','SHIPPING_LABEL') THEN t.amount
                      WHEN t.txn_type IN ('SAFET_CLAIM','SAFE_T_CLAIM') AND t.amount < 0 THEN t.amount
                      ELSE 0 END), 0) AS s_expenses,
    COALESCE(SUM(CASE WHEN t.txn_type = 'SALE' THEN COALESCE(t.product_sales, 0) ELSE 0 END), 0) AS s_prod_charges,
    COALESCE(SUM(CASE WHEN t.txn_type = 'SALE' THEN COALESCE(t.shipping_credits, 0) ELSE 0 END), 0) AS s_ship_credits,
    COALESCE(SUM(CASE WHEN t.txn_type IN ('SAFET_CLAIM','SAFE_T_CLAIM','ADJUSTMENT') AND t.amount > 0 THEN t.amount
                      WHEN t.txn_type = 'SHIPPING_LABEL' AND t.amount > 0 THEN t.amount
                      ELSE 0 END), 0) AS s_other_credits,
    COALESCE(SUM(CASE WHEN t.txn_type = 'SALE' THEN COALESCE(t.fba_fees, 0)
                      WHEN t.txn_type = 'FBA_FEE' THEN t.amount
                      ELSE 0 END), 0) AS s_fba_fees,
    COALESCE(SUM(CASE WHEN t.txn_type = 'SHIPPING_LABEL' AND t.amount < 0 THEN t.amount ELSE 0 END), 0) AS s_amz_shipping,
    COALESCE(SUM(CASE WHEN t.txn_type = 'SALE' THEN COALESCE(t.selling_fees, 0)
                      WHEN t.txn_type = 'REFERRAL_FEE' THEN t.amount
                      ELSE 0 END), 0) AS s_amz_fees,
    COALESCE(SUM(CASE WHEN t.txn_type = 'SALE' THEN COALESCE(t.other_fees, 0)
                      WHEN t.txn_type IN ('OTHER_FEE','PACKING_FEE') THEN t.amount
                      WHEN t.txn_type IN ('SAFET_CLAIM','SAFE_T_CLAIM','ADJUSTMENT') AND t.amount < 0 THEN t.amount
                      ELSE 0 END), 0) AS s_other_expenses
FROM transactions t
WHERE TRIM(t.settlement_id) = @smId
  AND COALESCE(t.external_txn_id, '') NOT LIKE 'EBAY_SUP_%'
  AND COALESCE(t.external_txn_id, '') NOT LIKE 'AMZ_SUP_%'
  AND COALESCE(t.external_txn_id, '') NOT LIKE 'VEEQO_%'
GROUP BY UPPER(t.platform), TRIM(t.settlement_id)
LIMIT 1;", conn))
        {
            smCmd.Parameters.AddWithValue("@smId", activeSettleId);
            await using var smR = await smCmd.ExecuteReaderAsync();
            if (await smR.ReadAsync())
            {
                foundSm = true;
                sPlat = smR.IsDBNull("s_plat") ? "" : smR.GetString("s_plat");
                sId = smR.IsDBNull("s_id") ? activeSettleId! : smR.GetString("s_id");
                sMin = smR.IsDBNull("s_min") ? sd : smR.GetDateTime("s_min").Date;
                sMax = smR.IsDBNull("s_max") ? ed : smR.GetDateTime("s_max").Date;
                sCnt = smR.IsDBNull("s_cnt") ? 0 : smR.GetInt32("s_cnt");
                sNet = smR.IsDBNull("s_net") ? 0m : smR.GetDecimal("s_net");
                sSales = smR.IsDBNull("s_sales") ? 0m : smR.GetDecimal("s_sales");
                sRefunds = smR.IsDBNull("s_refunds") ? 0m : smR.GetDecimal("s_refunds");
                sRefundedSales = smR.IsDBNull("s_ref_sales") ? 0m : smR.GetDecimal("s_ref_sales");
                sRefundedExp = smR.IsDBNull("s_ref_exp") ? 0m : smR.GetDecimal("s_ref_exp");
                sExpenses = smR.IsDBNull("s_expenses") ? 0m : smR.GetDecimal("s_expenses");
                sProdCharges = smR.IsDBNull("s_prod_charges") ? 0m : smR.GetDecimal("s_prod_charges");
                sShipCredits = smR.IsDBNull("s_ship_credits") ? 0m : smR.GetDecimal("s_ship_credits");
                sOtherCredits = smR.IsDBNull("s_other_credits") ? 0m : smR.GetDecimal("s_other_credits");
                sFbaFees = smR.IsDBNull("s_fba_fees") ? 0m : smR.GetDecimal("s_fba_fees");
                sAmzShipping = smR.IsDBNull("s_amz_shipping") ? 0m : smR.GetDecimal("s_amz_shipping");
                sAmzFees = smR.IsDBNull("s_amz_fees") ? 0m : smR.GetDecimal("s_amz_fees");
                sOtherExpenses = smR.IsDBNull("s_other_expenses") ? 0m : smR.GetDecimal("s_other_expenses");
            }
        }

        if (foundSm)
        {
            sd = sMin;
            ed = sMax;
            var sProceeds = sSales + sRefunds + sExpenses;
            // Linked external Veeqo shipping for orders in this settlement
            await using (var vCmd = new MySqlCommand(@"
SELECT COALESCE(SUM(v.amount), 0)
FROM transactions v
WHERE v.txn_type = 'SHIPPING_LABEL'
  AND COALESCE(v.external_txn_id, '') LIKE 'VEEQO_%'
  AND COALESCE(TRIM(v.settlement_id), '') = ''
  AND UPPER(v.platform) = @vp
  AND v.external_order_id IN (
      SELECT DISTINCT s2.external_order_id
      FROM transactions s2
      WHERE TRIM(s2.settlement_id) = @vs
        AND UPPER(s2.platform) = @vp
        AND s2.txn_type = 'SALE'
        AND s2.external_order_id IS NOT NULL
        AND TRIM(s2.external_order_id) <> ''
  );", conn))
            {
                vCmd.Parameters.AddWithValue("@vp", sPlat);
                vCmd.Parameters.AddWithValue("@vs", sId);
                var vo = await vCmd.ExecuteScalarAsync();
                if (vo != null && vo != DBNull.Value) sVeeqo = Convert.ToDecimal(vo);
            }

            // Match Amazon bank transfer for THIS settlement (Amazon logs a settlement's payout
            // inside the NEXT settlement ID, so match by exact ABS(amount) ~= ABS(netProceeds) within +14 days)
            decimal? transferAmt = null;
            string? transferDate = null, transferRef = null, transferSettleId = null;
            await using (var trCmd = new MySqlCommand(@"
SELECT posted_at, amount, COALESCE(description, '') AS descr, TRIM(COALESCE(settlement_id, '')) AS sid
FROM transactions
WHERE UPPER(platform) = @tp
  AND txn_type IN ('PAYOUT','TRANSFER','DISBURSEMENT')
  AND ABS(ABS(amount) - ABS(@tNet)) < 0.02
  AND posted_at >= @tMin AND posted_at <= DATE_ADD(@tMax, INTERVAL 14 DAY)
ORDER BY (CASE WHEN TRIM(COALESCE(settlement_id, '')) <> @tSid THEN 0 ELSE 1 END), posted_at ASC
LIMIT 1;", conn))
            {
                trCmd.Parameters.AddWithValue("@tp", sPlat);
                trCmd.Parameters.AddWithValue("@tNet", sProceeds != 0 ? sProceeds : sNet);
                trCmd.Parameters.AddWithValue("@tMin", sMin);
                trCmd.Parameters.AddWithValue("@tMax", sMax);
                trCmd.Parameters.AddWithValue("@tSid", sId);
                await using var trR = await trCmd.ExecuteReaderAsync();
                if (await trR.ReadAsync())
                {
                    transferAmt = Math.Abs(trR.GetDecimal("amount"));
                    transferDate = trR.GetDateTime("posted_at").ToString("yyyy-MM-dd");
                    transferSettleId = trR.GetString("sid");
                    var descr = trR.GetString("descr");
                    var mRef = Regex.Match(descr, @"Bank Transfer ID:\s*([A-Z0-9]+)", RegexOptions.IgnoreCase);
                    transferRef = mRef.Success ? mRef.Groups[1].Value : (string.IsNullOrWhiteSpace(descr) ? null : descr);
                }
            }

            // Also capture any PAYOUT/TRANSFER row stored INSIDE this settlement (usually previous cycle's payout)
            decimal? prevTransferAmt = null;
            string? prevTransferDate = null, prevTransferRef = null;
            await using (var ptCmd = new MySqlCommand(@"
SELECT posted_at, amount, COALESCE(description, '') AS descr
FROM transactions
WHERE UPPER(platform) = @ptp
  AND TRIM(COALESCE(settlement_id, '')) = @ptSid
  AND txn_type IN ('PAYOUT','TRANSFER','DISBURSEMENT')
ORDER BY posted_at ASC
LIMIT 1;", conn))
            {
                ptCmd.Parameters.AddWithValue("@ptp", sPlat);
                ptCmd.Parameters.AddWithValue("@ptSid", sId);
                await using var ptR = await ptCmd.ExecuteReaderAsync();
                if (await ptR.ReadAsync())
                {
                    prevTransferAmt = Math.Abs(ptR.GetDecimal("amount"));
                    prevTransferDate = ptR.GetDateTime("posted_at").ToString("yyyy-MM-dd");
                    var descr = ptR.GetString("descr");
                    var mRef = Regex.Match(descr, @"Bank Transfer ID:\s*([A-Z0-9]+)", RegexOptions.IgnoreCase);
                    prevTransferRef = mRef.Success ? mRef.Groups[1].Value : null;
                }
            }

            selectedSettlement = new
            {
                settlementId = sId,
                platform = sPlat,
                minDate = sMin.ToString("yyyy-MM-dd"),
                maxDate = sMax.ToString("yyyy-MM-dd"),
                periodLabel = $"{sMin:yyyy-MM-dd} to {sMax:yyyy-MM-dd}",
                txnCount = sCnt,
                netAmount = sNet,
                beginningBalance = 0m,
                netProceeds = (sProdCharges + sShipCredits + sOtherCredits + sRefundedExp + sRefundedSales + sFbaFees + sAmzShipping + sAmzFees + sOtherExpenses) != 0
                    ? (sProdCharges + sShipCredits + sOtherCredits + sRefundedExp + sRefundedSales + sFbaFees + sAmzShipping + sAmzFees + sOtherExpenses)
                    : sNet,
                sales = sProdCharges + sShipCredits + sOtherCredits,
                productCharges = sProdCharges,
                shippingCredits = sShipCredits,
                otherCredits = sOtherCredits,
                refunds = sRefunds,
                refundedSales = sRefundedSales,
                refundedExpenses = sRefundedExp,
                expenses = sFbaFees + sAmzShipping + sAmzFees + sOtherExpenses,
                fbaFees = sFbaFees,
                amazonShipping = sAmzShipping,
                amazonFees = sAmzFees,
                otherExpenses = sOtherExpenses,
                veeqoShipping = sVeeqo,
                netAfterVeeqo = sNet + sVeeqo,
                transferAmount = transferAmt,
                transferDate,
                transferRef,
                transferLoggedInSettlement = transferSettleId,
                prevCycleTransferAmount = prevTransferAmt,
                prevCycleTransferDate = prevTransferDate,
                prevCycleTransferRef = prevTransferRef
            };
        }
    }

    var ledgerRows = new List<object>();

    decimal grossSales = 0, shippingCredits = 0, refunds = 0, refundedSales = 0, refundedExpenses = 0, referralFees = 0, packingFees = 0, fbaFees = 0, safetClaim = 0, otherFees = 0;
    decimal veeqoShipping = 0, amazonShipping = 0, walmartShipping = 0, ebayShipping = 0;
    decimal expensesTotal = 0, totalCogs = 0, movementTotalCogs = 0;
    int unitsSold = 0;
    var orderIds = new HashSet<string>(StringComparer.OrdinalIgnoreCase);

    // Master SKU & Platform accumulators
    var skuAcc = new Dictionary<string, PnlSkuAccum>(StringComparer.OrdinalIgnoreCase);
    var platAcc = new Dictionary<string, PnlPlatformAccum>(StringComparer.OrdinalIgnoreCase);
    var expCatAcc = new Dictionary<string, PnlExpenseCatAccum>(StringComparer.OrdinalIgnoreCase);

    // Load COGS & weighted average unit cost by Master SKU inside date range (distinct parameter names @cs/@ce)
    var cogsBySkuId = new Dictionary<ulong, decimal>();
    var qtyBySkuId = new Dictionary<ulong, decimal>();
    var unitCostBySkuId = new Dictionary<ulong, decimal>();
    await using (var cogsCmd = new MySqlCommand(@"
SELECT sku_id,
       COALESCE(SUM(ABS(qty_delta) * COALESCE(unit_cost, 0)), 0) AS sku_cogs,
       COALESCE(SUM(ABS(qty_delta)), 0) AS sku_qty
FROM inventory_movements
WHERE movement_type IN ('SALE', 'BUNDLE_OUT')
  AND created_at >= @cs AND created_at < @ce
GROUP BY sku_id;", conn))
    {
        cogsCmd.Parameters.AddWithValue("@cs", sd);
        cogsCmd.Parameters.AddWithValue("@ce", ed.AddDays(1));
        await using var cr = await cogsCmd.ExecuteReaderAsync();
        while (await cr.ReadAsync())
        {
            var sid = cr.GetUInt64("sku_id");
            var val = cr.GetDecimal("sku_cogs");
            var q = cr.GetDecimal("sku_qty");
            cogsBySkuId[sid] = val;
            qtyBySkuId[sid] = q;
            if (q > 0) unitCostBySkuId[sid] = val / q;
            movementTotalCogs += val;
        }
    }

    // Fallback latest lot unit cost per Master SKU (used only if a sold SKU has no movement in window)
    var fallbackLotCostBySkuId = new Dictionary<ulong, decimal>();
    await using (var lotCostCmd = new MySqlCommand(@"
SELECT l.sku_id, COALESCE(l.unit_cost, 0) AS unit_cost
FROM inventory_lots l
INNER JOIN (
    SELECT sku_id, MAX(lot_id) AS max_lot_id
    FROM inventory_lots
    WHERE COALESCE(unit_cost, 0) > 0
    GROUP BY sku_id
) latest ON latest.sku_id = l.sku_id AND latest.max_lot_id = l.lot_id;", conn))
    {
        await using var lr = await lotCostCmd.ExecuteReaderAsync();
        while (await lr.ReadAsync())
        {
            fallbackLotCostBySkuId[lr.GetUInt64("sku_id")] = lr.GetDecimal("unit_cost");
        }
    }

    bool includeTxns = string.IsNullOrWhiteSpace(txnType) || !txnType.Equals("EXPENSE", StringComparison.OrdinalIgnoreCase);
    bool includeExps = (string.IsNullOrWhiteSpace(txnType) || txnType.Equals("ALL", StringComparison.OrdinalIgnoreCase) || txnType.Equals("EXPENSE", StringComparison.OrdinalIgnoreCase))
                       && (string.IsNullOrWhiteSpace(platform) || platform.Equals("ALL", StringComparison.OrdinalIgnoreCase) || platform.Equals("EXPENSES", StringComparison.OrdinalIgnoreCase))
                       && (string.IsNullOrWhiteSpace(sku) || sku.Equals("ALL", StringComparison.OrdinalIgnoreCase));

    if (includeTxns)
    {
        var tSql = @"
SELECT
    t.txn_id,
    t.platform,
    t.external_txn_id,
    t.posted_at,
    t.txn_type,
    t.amount,
    t.quantity,
    t.product_sales,
    t.shipping_credits,
    t.selling_fees,
    t.fba_fees,
    t.other_fees,
    t.platform_sku,
    t.external_order_id,
    t.settlement_id,
    t.description,
    COALESCE(m_map.sku_id, s_direct.sku_id) AS resolved_sku_id,
    COALESCE(m_map.sku_code, s_direct.sku_code, t.platform_sku) AS resolved_sku_code,
    COALESCE(m_map.title, s_direct.title, '') AS resolved_title,
    COALESCE(NULLIF(TRIM(m_map.image_path), ''), NULLIF(TRIM(s_direct.image_path), '')) AS resolved_img
FROM transactions t
LEFT JOIN marketplace_listings ml
  ON ml.platform = t.platform AND ml.platform_sku = t.platform_sku
LEFT JOIN (
    SELECT listing_id, MIN(sku_id) AS sku_id
    FROM listing_bundle_items
    GROUP BY listing_id
) lbi
  ON lbi.listing_id = ml.listing_id
LEFT JOIN internal_skus m_map
  ON m_map.sku_id = lbi.sku_id
LEFT JOIN internal_skus s_direct
  ON s_direct.sku_code = t.platform_sku
WHERE t.external_txn_id NOT LIKE 'EBAY_SUP_%'
  AND t.external_txn_id NOT LIKE 'AMZ_SUP_%'
";
        await using var tCmd = new MySqlCommand { Connection = conn };
        if (hasSettlement)
        {
            // Include settlement's own rows PLUS any un-settled SHIPPING_LABEL (e.g. VEEQO_*)
            // whose external_order_id matches a SALE row in this settlement (never double-counts).
            tSql += @" AND (
                TRIM(t.settlement_id) = @tSettleId
                OR (
                    t.txn_type = 'SHIPPING_LABEL'
                    AND COALESCE(NULLIF(TRIM(t.settlement_id), ''), '') = ''
                    AND COALESCE(NULLIF(TRIM(t.external_order_id), ''), '') <> ''
                    AND t.external_order_id IN (
                        SELECT DISTINCT s2.external_order_id
                        FROM transactions s2
                        WHERE TRIM(s2.settlement_id) = @tSettleId
                          AND s2.txn_type = 'SALE'
                          AND s2.external_order_id IS NOT NULL
                          AND TRIM(s2.external_order_id) <> ''
                    )
                )
            ) ";
            tCmd.Parameters.AddWithValue("@tSettleId", activeSettleId);
        }
        else
        {
            tSql += " AND t.posted_at >= @fs AND t.posted_at < @fe ";
            tCmd.Parameters.AddWithValue("@fs", sd);
            tCmd.Parameters.AddWithValue("@fe", ed.AddDays(1));
        }

        if (!string.IsNullOrWhiteSpace(platform) && !platform.Equals("ALL", StringComparison.OrdinalIgnoreCase))
        {
            tSql += " AND t.platform = @tPlat ";
            tCmd.Parameters.AddWithValue("@tPlat", platform.Trim().ToUpperInvariant());
        }
        if (!string.IsNullOrWhiteSpace(sku) && !sku.Equals("ALL", StringComparison.OrdinalIgnoreCase))
        {
            tSql += " AND (t.platform_sku = @tSku OR COALESCE(m_map.sku_code, s_direct.sku_code) = @tSku) ";
            tCmd.Parameters.AddWithValue("@tSku", sku.Trim());
        }
        if (!string.IsNullOrWhiteSpace(txnType) && !txnType.Equals("ALL", StringComparison.OrdinalIgnoreCase))
        {
            tSql += " AND t.txn_type = @tType ";
            tCmd.Parameters.AddWithValue("@tType", txnType.Trim().ToUpperInvariant());
        }
        if (!string.IsNullOrWhiteSpace(statusFilter) && !statusFilter.Equals("ALL", StringComparison.OrdinalIgnoreCase))
        {
            tSql += " AND UPPER(COALESCE(t.txn_status, '')) = @tStatus ";
            tCmd.Parameters.AddWithValue("@tStatus", statusFilter.Trim().ToUpperInvariant());
        }
        if (!string.IsNullOrWhiteSpace(search))
        {
            tSql += @" AND (t.description LIKE @tQ OR t.txn_type LIKE @tQ OR t.platform_sku LIKE @tQ
                            OR COALESCE(m_map.sku_code, s_direct.sku_code, '') LIKE @tQ
                            OR t.external_order_id LIKE @tQ OR t.settlement_id LIKE @tQ
                            OR DATE_FORMAT(t.posted_at, '%Y-%m-%d') LIKE @tQ) ";
            tCmd.Parameters.AddWithValue("@tQ", $"%{search.Trim()}%");
        }
        tSql += " ORDER BY t.posted_at DESC, t.txn_id DESC; ";
        tCmd.CommandText = tSql;

        await using var rdr = await tCmd.ExecuteReaderAsync();
        while (await rdr.ReadAsync())
        {
            var plat = rdr.GetString("platform").ToUpperInvariant();
            var tt = rdr.GetString("txn_type").ToUpperInvariant();
            var extId = rdr.GetString("external_txn_id");
            var amt = rdr.GetDecimal("amount");
            var qty = rdr.IsDBNull("quantity") ? 0 : rdr.GetInt32("quantity");
            var ps = rdr.IsDBNull("product_sales") ? 0m : rdr.GetDecimal("product_sales");
            var shc = rdr.IsDBNull("shipping_credits") ? 0m : rdr.GetDecimal("shipping_credits");
            var sf = rdr.IsDBNull("selling_fees") ? 0m : rdr.GetDecimal("selling_fees");
            var ff = rdr.IsDBNull("fba_fees") ? 0m : rdr.GetDecimal("fba_fees");
            var of = rdr.IsDBNull("other_fees") ? 0m : rdr.GetDecimal("other_fees");
            var oid = rdr.IsDBNull("external_order_id") ? "" : rdr.GetString("external_order_id");
            var settle = rdr.IsDBNull("settlement_id") ? "" : rdr.GetString("settlement_id");
            var desc = rdr.IsDBNull("description") ? "" : rdr.GetString("description");
            var posted = rdr.GetDateTime("posted_at");

            ulong? resolvedSkuId = rdr.IsDBNull("resolved_sku_id") ? null : rdr.GetUInt64("resolved_sku_id");
            var resolvedSkuCode = rdr.IsDBNull("resolved_sku_code") ? "" : rdr.GetString("resolved_sku_code");
            var resolvedTitle = rdr.IsDBNull("resolved_title") ? "" : rdr.GetString("resolved_title");
            var resolvedImg = rdr.IsDBNull("resolved_img") ? null : rdr.GetString("resolved_img");
            var photoUrl = BuildPhotoUrl(resolvedImg);

            var skuKey = !string.IsNullOrWhiteSpace(resolvedSkuCode) ? resolvedSkuCode : "(Unmapped)";
            if (!skuAcc.TryGetValue(skuKey, out var sa))
            {
                sa = new PnlSkuAccum { SkuId = resolvedSkuId, SkuCode = skuKey, Title = resolvedTitle, PhotoUrl = photoUrl };
                skuAcc[skuKey] = sa;
            }
            if (!platAcc.TryGetValue(plat, out var pa))
            {
                pa = new PnlPlatformAccum { Platform = plat };
                platAcc[plat] = pa;
            }

            // Strictly exclude non-P&L payout/transfer/reserve/tax rows from all P&L math
            bool isNonPnlType = tt is "PAYOUT" or "TRANSFER" or "DISBURSEMENT" or "WITHDRAWAL"
                or "DEPOSIT" or "BANK_TRANSFER" or "RESERVE" or "TAX_COLLECTED" or "TAX_REMITTED"
                or "TAX_WITHHELD" or "PRODUCT_TAX";

            if (!isNonPnlType)
            {
                switch (tt)
                {
                    case "SALE":
                    {
                        var saleVal = ps != 0 ? ps : amt;
                        grossSales += saleVal;
                        shippingCredits += shc;
                        unitsSold += qty;
                        sa.GrossSales += saleVal;
                        sa.ShippingCredits += shc;
                        sa.UnitsSold += qty;
                        if (qty != 0)
                            sa.UnitsByPlatform[plat] = sa.UnitsByPlatform.TryGetValue(plat, out var curU) ? curU + qty : qty;
                        pa.GrossSales += saleVal;
                        pa.ShippingCredits += shc;
                        pa.UnitsSold += qty;
                        if (!string.IsNullOrWhiteSpace(oid))
                        {
                            orderIds.Add(oid);
                            sa.OrderIds.Add(oid);
                            pa.OrderIds.Add(oid);
                        }
                        // Fee sub-columns on SALE rows (do NOT add amount)
                        referralFees += sf;
                        fbaFees += ff;
                        otherFees += of;
                        var saleSubFees = sf + ff + of;
                        if (saleSubFees != 0)
                        {
                            sa.Fees += saleSubFees;
                            pa.Fees += saleSubFees;
                        }
                        break;
                    }
                    case "REFUND":
                    case "RETURN":
                    {
                        // amount is already net of refunded fees/other adjustments; track Seller Central split separately
                        refunds += amt;
                        refundedSales += (ps + shc);
                        refundedExpenses += (sf + ff + of);
                        sa.Refunds += amt;
                        pa.Refunds += amt;
                        break;
                    }
                    case "SHIPPING_LABEL":
                    {
                        // Count shipping ONCE; NEVER add other_fees from SHIPPING_LABEL to otherFees
                        if (extId.StartsWith("VEEQO_", StringComparison.OrdinalIgnoreCase)) veeqoShipping += amt;
                        else if (plat == "AMAZON") amazonShipping += amt;
                        else if (plat == "WALMART") walmartShipping += amt;
                        else if (plat == "EBAY") ebayShipping += amt;
                        else otherFees += amt;
                        sa.Shipping += amt;
                        pa.Shipping += amt;
                        break;
                    }
                    case "FBA_FEE":
                    {
                        var fbaVal = ff != 0 ? ff : amt;
                        fbaFees += fbaVal;
                        sa.Fees += fbaVal;
                        pa.Fees += fbaVal;
                        break;
                    }
                    case "REFERRAL_FEE":
                    {
                        var refVal = sf != 0 ? sf : amt;
                        referralFees += refVal;
                        sa.Fees += refVal;
                        pa.Fees += refVal;
                        break;
                    }
                    case "OTHER_FEE":
                    {
                        otherFees += amt;
                        sa.Fees += amt;
                        pa.Fees += amt;
                        break;
                    }
                    case "PACKING_FEE":
                    {
                        packingFees += amt;
                        sa.Fees += amt;
                        pa.Fees += amt;
                        break;
                    }
                    case "SAFET_CLAIM":
                    case "SAFE_T_CLAIM":
                    {
                        safetClaim += amt;
                        break;
                    }
                    default:
                    {
                        // Remaining miscellaneous P&L fee rows (already excludes PAYOUT/TRANSFER/etc.)
                        otherFees += amt;
                        sa.Fees += amt;
                        pa.Fees += amt;
                        break;
                    }
                }
            }

            ledgerRows.Add(new
            {
                rowKind = "txn",
                id = rdr.GetUInt64("txn_id"),
                date = posted.ToString("yyyy-MM-dd"),
                platform = plat,
                orderId = oid,
                skuCode = resolvedSkuCode,
                photoUrl,
                type = tt,
                description = desc,
                qty,
                amount = amt,
                category = "",
                vendor = "",
                receiptRef = settle,
                notes = "",
                productSales = ps,
                sellingFees = sf,
                fbaFees = ff,
                otherFees = of
            });
        }
    }

    if (includeExps)
    {
        var eSql = @"
SELECT expense_id, expense_date, category, vendor, amount, receipt_ref, schedule_c_line, notes
FROM expenses
WHERE expense_date >= @es AND expense_date <= @ee
";
        await using var eCmd = new MySqlCommand { Connection = conn };
        eCmd.Parameters.AddWithValue("@es", sd);
        eCmd.Parameters.AddWithValue("@ee", ed);
        if (!string.IsNullOrWhiteSpace(search))
        {
            eSql += " AND (category LIKE @eQ OR vendor LIKE @eQ OR receipt_ref LIKE @eQ OR notes LIKE @eQ OR DATE_FORMAT(expense_date, '%Y-%m-%d') LIKE @eQ) ";
            eCmd.Parameters.AddWithValue("@eQ", $"%{search.Trim()}%");
        }
        eSql += " ORDER BY expense_date DESC, expense_id DESC; ";
        eCmd.CommandText = eSql;

        await using var er = await eCmd.ExecuteReaderAsync();
        while (await er.ReadAsync())
        {
            var amt = Math.Abs(er.GetDecimal("amount"));
            expensesTotal += amt;
            var cat = er.IsDBNull("category") ? "Uncategorized" : (string.IsNullOrWhiteSpace(er.GetString("category")) ? "Uncategorized" : er.GetString("category"));
            var vendor = er.IsDBNull("vendor") ? "" : er.GetString("vendor");
            var refStr = er.IsDBNull("receipt_ref") ? "" : er.GetString("receipt_ref");
            var line = er.IsDBNull("schedule_c_line") ? "" : er.GetString("schedule_c_line");
            var notes = er.IsDBNull("notes") ? "" : er.GetString("notes");
            var dt = er.GetDateTime("expense_date").ToString("yyyy-MM-dd");

            if (!expCatAcc.TryGetValue(cat, out var ea))
            {
                ea = new PnlExpenseCatAccum { Category = cat, ScheduleCLine = line };
                expCatAcc[cat] = ea;
            }
            ea.Count++;
            ea.Total += amt;
            if (string.IsNullOrWhiteSpace(ea.ScheduleCLine) && !string.IsNullOrWhiteSpace(line)) ea.ScheduleCLine = line;

            if (!platAcc.TryGetValue("EXPENSES", out var epa))
            {
                epa = new PnlPlatformAccum { Platform = "EXPENSES" };
                platAcc["EXPENSES"] = epa;
            }
            epa.Expenses += amt;

            ledgerRows.Add(new
            {
                rowKind = "expense",
                id = er.GetUInt64("expense_id"),
                date = dt,
                platform = "EXPENSES",
                orderId = refStr,
                skuCode = "",
                photoUrl = (string?)null,
                type = "EXPENSE",
                description = $"{vendor} — {cat}" + (string.IsNullOrWhiteSpace(notes) ? "" : $" ({notes})"),
                qty = 0,
                amount = -amt,
                category = cat,
                vendor,
                receiptRef = refStr,
                scheduleCLine = line,
                notes
            });
        }
    }

    // Platform/settlement/SKU-aware COGS allocation so sum(bySku.cogs) == sum(byPlatform.cogs) == settlement.cogs
    bool isUnfilteredAll = !hasSettlement
        && (string.IsNullOrWhiteSpace(platform) || platform.Equals("ALL", StringComparison.OrdinalIgnoreCase))
        && (string.IsNullOrWhiteSpace(sku) || sku.Equals("ALL", StringComparison.OrdinalIgnoreCase))
        && (string.IsNullOrWhiteSpace(txnType) || txnType.Equals("ALL", StringComparison.OrdinalIgnoreCase))
        && string.IsNullOrWhiteSpace(search);

    var matchedMovementSkuIds = new HashSet<ulong>();
    foreach (var sa in skuAcc.Values)
    {
        if (!sa.SkuId.HasValue) continue;
        var sid = sa.SkuId.Value;

        decimal skuCogs = 0m;
        if (isUnfilteredAll && cogsBySkuId.TryGetValue(sid, out var exactMovCogs))
        {
            // Exact movement total for ALL-platform date range
            skuCogs = Math.Round(exactMovCogs, 2);
            matchedMovementSkuIds.Add(sid);
        }
        else
        {
            // Weighted avg unit cost from movements in window (fallback to latest lot unit cost)
            decimal unitCost = 0m;
            if (unitCostBySkuId.TryGetValue(sid, out var wc) && wc > 0m) unitCost = wc;
            else if (fallbackLotCostBySkuId.TryGetValue(sid, out var lc) && lc > 0m) unitCost = lc;
            skuCogs = Math.Round(sa.UnitsSold * unitCost, 2);
        }

        if (skuCogs == 0m) continue;
        sa.Cogs = skuCogs;

        // Distribute skuCogs across platforms proportionally to units sold (last platform absorbs rounding cent)
        var platUnits = sa.UnitsByPlatform
            .Where(kv => kv.Value > 0 && !kv.Key.Equals("VEEQO", StringComparison.OrdinalIgnoreCase))
            .OrderBy(kv => kv.Key, StringComparer.OrdinalIgnoreCase)
            .ToList();
        var totalPlatUnits = platUnits.Sum(kv => kv.Value);
        if (totalPlatUnits > 0)
        {
            decimal allocated = 0m;
            for (int i = 0; i < platUnits.Count; i++)
            {
                var pKey = platUnits[i].Key;
                var share = (i == platUnits.Count - 1)
                    ? (skuCogs - allocated)
                    : Math.Round(skuCogs * platUnits[i].Value / totalPlatUnits, 2);
                allocated += share;
                if (platAcc.TryGetValue(pKey, out var paTarget))
                    paTarget.Cogs += share;
            }
        }
    }

    // For unfiltered ALL-platform views, keep exact movementTotalCogs even if a SKU had movements without a matched SALE row
    totalCogs = skuAcc.Values.Sum(s => s.Cogs);
    if (isUnfilteredAll && Math.Abs(movementTotalCogs - totalCogs) >= 0.01m)
    {
        var unmatchedCogs = cogsBySkuId
            .Where(kv => !matchedMovementSkuIds.Contains(kv.Key))
            .Sum(kv => kv.Value);
        if (unmatchedCogs != 0m)
        {
            totalCogs = Math.Round(totalCogs + unmatchedCogs, 2);
        }
    }

    var bySku = skuAcc.Values.Select(sa =>
    {
        var supply = Math.Round(sa.UnitsSold * AvgSupplyCostPerSale, 2);
        var rev = sa.GrossSales + sa.ShippingCredits;
        var net = rev + sa.Refunds + sa.Fees + sa.Shipping - sa.Cogs - supply;
        var cost = Math.Abs(sa.Refunds) + Math.Abs(sa.Fees) + Math.Abs(sa.Shipping) + sa.Cogs + supply;
        var margin = rev > 0 ? Math.Round((net / rev) * 100m, 1) : 0m;
        var roi = cost > 0 ? Math.Round((net / cost) * 100m, 1) : 0m;
        return new
        {
            skuId = sa.SkuId,
            skuCode = sa.SkuCode,
            title = sa.Title,
            photoUrl = sa.PhotoUrl,
            unitsSold = sa.UnitsSold,
            ordersCount = sa.OrderIds.Count,
            grossSales = sa.GrossSales,
            shippingCredits = sa.ShippingCredits,
            refunds = sa.Refunds,
            fees = sa.Fees,
            shipping = sa.Shipping,
            cogs = sa.Cogs,
            supplyCost = supply,
            netProfit = net,
            marginPct = margin,
            roiPct = roi
        };
    }).OrderByDescending(x => x.netProfit).ToList();

    var byPlatform = platAcc.Values.Where(pa => !pa.Platform.Equals("VEEQO", StringComparison.OrdinalIgnoreCase)).Select(pa =>
    {
        var supply = Math.Round(pa.UnitsSold * AvgSupplyCostPerSale, 2);
        var rev = pa.GrossSales + pa.ShippingCredits;
        var net = rev + pa.Refunds + pa.Fees + pa.Shipping - pa.Cogs - pa.Expenses - supply;
        var cost = Math.Abs(pa.Refunds) + Math.Abs(pa.Fees) + Math.Abs(pa.Shipping) + pa.Cogs + pa.Expenses + supply;
        var margin = rev > 0 ? Math.Round((net / rev) * 100m, 1) : 0m;
        var roi = cost > 0 ? Math.Round((net / cost) * 100m, 1) : 0m;
        return new
        {
            platform = pa.Platform,
            unitsSold = pa.UnitsSold,
            ordersCount = pa.OrderIds.Count,
            grossSales = pa.GrossSales,
            shippingCredits = pa.ShippingCredits,
            refunds = pa.Refunds,
            fees = pa.Fees,
            shipping = pa.Shipping,
            cogs = pa.Cogs,
            supplyCost = supply,
            expenses = pa.Expenses,
            netProfit = net,
            marginPct = margin,
            roiPct = roi
        };
    }).OrderByDescending(x => x.grossSales).ToList();

    var expensesByCategory = expCatAcc.Values
        .Select(e => new { category = e.Category, count = e.Count, total = e.Total, scheduleCLine = e.ScheduleCLine })
        .OrderByDescending(e => e.total)
        .ToList();

    var revenueTotal = grossSales + shippingCredits + refunds + safetClaim;
    var revenueBase = grossSales + shippingCredits;
    var shippingTotal = veeqoShipping + amazonShipping + walmartShipping + ebayShipping;
    var feesTotal = referralFees + packingFees + fbaFees + otherFees;
    var supplyCost = Math.Round(unitsSold * AvgSupplyCostPerSale, 2);
    var totalCosts = Math.Abs(feesTotal) + Math.Abs(shippingTotal) + Math.Abs(totalCogs) + Math.Abs(supplyCost) + Math.Abs(expensesTotal) + Math.Abs(refunds);
    var netProfit = revenueTotal + feesTotal + shippingTotal - totalCogs - supplyCost - expensesTotal;
    var roiPct = totalCosts > 0 ? Math.Round((netProfit / totalCosts) * 100m, 1) : 0m;
    var marginPct = revenueBase > 0 ? Math.Round((netProfit / revenueBase) * 100m, 1) : 0m;

    return Results.Ok(new
    {
        startDate = sd.ToString("yyyy-MM-dd"),
        endDate = ed.ToString("yyyy-MM-dd"),
        selectedSettlement,
        settlement = new
        {
            grossSales,
            shippingCredits,
            revenueTotal,
            refunds,
            refundedSales,
            refundedExpenses,
            safetClaim,
            referralFees,
            packingFees,
            fbaFees,
            otherFees,
            feesTotal,
            veeqoShipping,
            amazonShipping,
            walmartShipping,
            ebayShipping,
            shippingTotal,
            cogs = totalCogs,
            avgSupplyCostPerSale = AvgSupplyCostPerSale,
            supplyCost,
            expensesTotal,
            totalCosts,
            netProfit,
            roiPct,
            marginPct,
            unitsSold,
            ordersCount = orderIds.Count
        },
        ledgerRows,
        bySku,
        byPlatform,
        expensesByCategory
    });
});

// SPA fallback so refreshing /Lots (or /lots, /skus, /pnl, etc.) always serves index.html
app.MapFallbackToFile("index.html");

app.Run();

// ---------------------------------------------------------------------------
// Helpers & DTOs
// ---------------------------------------------------------------------------
static string? BuildPhotoUrl(string? rawPath)
{
    if (string.IsNullOrWhiteSpace(rawPath)) return null;
    if (rawPath.StartsWith("/uploads/skus/", StringComparison.OrdinalIgnoreCase) ||
        rawPath.StartsWith("http://", StringComparison.OrdinalIgnoreCase) ||
        rawPath.StartsWith("https://", StringComparison.OrdinalIgnoreCase))
        return rawPath;

    var fileName = Path.GetFileName(rawPath.Replace('\\', '/'));
    return string.IsNullOrWhiteSpace(fileName) ? null : $"/uploads/skus/{Uri.EscapeDataString(fileName)}";
}

static string ComputeShortHash(string input)
{
    var bytes = SHA256.HashData(Encoding.UTF8.GetBytes(input));
    return Convert.ToHexString(bytes)[..16];
}

static string DetectFormat(List<string> headers, string? requestedPlatform)
{
    var joined = string.Join("|", headers);
    if (joined.Contains("partner sku") || joined.Contains("partner item name") || joined.Contains("transaction posted timestamp"))
        return "WALMART";
    if (joined.Contains("tracking number") && joined.Contains("label cost"))
        return "VEEQO";
    if (joined.Contains("payout id") || joined.Contains("final value fee") || joined.Contains("custom label"))
        return "EBAY";
    if (joined.Contains("settlement id") || joined.Contains("fba fees") || joined.Contains("selling fees"))
        return "AMAZON";
    return string.IsNullOrWhiteSpace(requestedPlatform) ? "AMAZON" : requestedPlatform.Trim().ToUpperInvariant();
}

static List<string> SplitDelimitedLine(string line, char delimiter)
{
    var result = new List<string>();
    var sb = new StringBuilder();
    bool inQuotes = false;
    for (int i = 0; i < line.Length; i++)
    {
        var ch = line[i];
        if (ch == '"')
        {
            if (inQuotes && i + 1 < line.Length && line[i + 1] == '"') { sb.Append('"'); i++; }
            else inQuotes = !inQuotes;
        }
        else if (ch == delimiter && !inQuotes)
        {
            result.Add(sb.ToString());
            sb.Clear();
        }
        else
        {
            sb.Append(ch);
        }
    }
    result.Add(sb.ToString());
    return result;
}

static decimal ParseDecimal(string s)
{
    if (string.IsNullOrWhiteSpace(s)) return 0m;
    s = s.Replace("$", "").Replace(",", "").Trim();
    return decimal.TryParse(s, NumberStyles.Any, CultureInfo.InvariantCulture, out var d) ? d : 0m;
}

static int ParseInt(string s, int fallback = 0)
{
    if (string.IsNullOrWhiteSpace(s)) return fallback;
    s = s.Replace(",", "").Trim();
    return int.TryParse(s, NumberStyles.Any, CultureInfo.InvariantCulture, out var v) ? v : fallback;
}

record ParsedImportRow(
    string Platform,
    string ExternalTxnId,
    DateTime PostedAt,
    string TxnType,
    decimal Amount,
    int Qty,
    decimal ProductSales,
    decimal ShippingCredits,
    decimal SellingFees,
    decimal FbaFees,
    decimal OtherFees,
    string PlatformSku,
    string ExternalOrderId,
    string SettlementId,
    string Description,
    decimal SalesTax = 0m,
    string? TxnStatus = null,
    DateTime? ReleaseDate = null,
    string? Fulfillment = null,
    string? ShipState = null);

record SkuCreateRequest(string SkuCode, string? Title, string? ImagePath);
record SkuUpdateRequest(string? SkuCode, string? Title, string? ImagePath);
record SkuMergeRequest(long SourceSkuId, long TargetSkuId);

record LotCreateRequest(
    long? SkuId,
    string? SkuCode,
    string? ItemDescription,
    DateTime? ReceivedAt,
    string? SourceRef,
    decimal UnitCost,
    int QtyReceived,
    int? QtyRemaining);

record LotAddQtyRequest(
    int AddQty,
    decimal? UnitCost,
    DateTime? ReceivedAt,
    string? SourceRef,
    string? ItemDescription);

record LotUpdateRequest(
    string? ItemDescription,
    DateTime? ReceivedAt,
    string? SourceRef,
    decimal? UnitCost,
    int? QtyReceived,
    int? QtyRemaining);

record MappingCreateRequest(string Platform, string PlatformSku, string? ListingTitle, long SkuId);

record ExpenseRequest(
    DateTime? ExpenseDate,
    string? Category,
    string? Vendor,
    decimal Amount,
    string? ReceiptRef,
    string? ScheduleCLine,
    string? Notes,
    bool AllowDuplicate = false);

record TransactionRequest(
    string? Platform,
    string? ExternalTxnId,
    DateTime? PostedAt,
    string? TxnType,
    decimal Amount,
    int Quantity,
    decimal ProductSales,
    decimal ShippingCredits,
    decimal SellingFees,
    decimal FbaFees,
    decimal OtherFees,
    string? PlatformSku,
    string? ExternalOrderId,
    string? SettlementId,
    string? Description,
    bool AllowDuplicate = false);

record CsvImportRequest(
    string? Platform,
    string? Delimiter,
    bool AutoCreateSkus,
    bool SyncMovements,
    bool DryRun,
    string Content);

class PnlSkuAccum
{
    public ulong? SkuId { get; set; }
    public string SkuCode { get; set; } = "";
    public string Title { get; set; } = "";
    public string? PhotoUrl { get; set; }
    public int UnitsSold { get; set; }
    public Dictionary<string, int> UnitsByPlatform { get; } = new(StringComparer.OrdinalIgnoreCase);
    public HashSet<string> OrderIds { get; } = new(StringComparer.OrdinalIgnoreCase);
    public decimal GrossSales { get; set; }
    public decimal ShippingCredits { get; set; }
    public decimal Refunds { get; set; }
    public decimal Fees { get; set; }
    public decimal Shipping { get; set; }
    public decimal Cogs { get; set; }
}

class PnlPlatformAccum
{
    public string Platform { get; set; } = "";
    public int UnitsSold { get; set; }
    public HashSet<string> OrderIds { get; } = new(StringComparer.OrdinalIgnoreCase);
    public decimal GrossSales { get; set; }
    public decimal ShippingCredits { get; set; }
    public decimal Refunds { get; set; }
    public decimal Fees { get; set; }
    public decimal Shipping { get; set; }
    public decimal Cogs { get; set; }
    public decimal Expenses { get; set; }
}

class PnlExpenseCatAccum
{
    public string Category { get; set; } = "";
    public int Count { get; set; }
    public decimal Total { get; set; }
    public string ScheduleCLine { get; set; } = "";
}
