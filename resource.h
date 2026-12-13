// Resource IDs for SetupBuilder.exe (GUI)
#pragma once

#define IDR_MENU            100
#define IDR_ACCEL           101

#define IDD_MAIN            200
#define IDD_PAGE_APP        201
#define IDD_PAGE_FILES      202
#define IDD_PAGE_SHORTCUTS  203
#define IDD_PAGE_RUN        204
#define IDD_PAGE_OPTIONS    205
#define IDD_PAGE_WEBUI      206
#define IDD_PAGE_COMPONENTS 207
#define IDD_EDIT_COMPONENT  213

// Web UI page
#define IDC_WEBUI_DIR       1500
#define IDC_WEBUI_BROWSE    1501
#define IDC_WEBUI_W         1502
#define IDC_WEBUI_H         1503
#define IDC_WEBUI_FALLBACK  1504
#define IDC_UWEBUI_DIR      1505
#define IDC_UWEBUI_BROWSE   1506
#define IDC_UWEBUI_W        1507
#define IDC_UWEBUI_H        1508
#define IDC_WEBUI_ENABLE    1509
#define IDC_WEBUI_SILENT    1510
#define IDC_WEBUI_SCOPE     1511
#define IDD_EDIT_FILE       210
#define IDD_EDIT_SHORTCUT   211
#define IDD_EDIT_RUN        212

// Main window
#define IDC_TAB             1000
#define IDC_LOG             1001
#define IDC_PROGRESS        1002
#define IDC_BUILD           1003
#define IDC_TEST            1004

// Application page
#define IDC_APPNAME         1100
#define IDC_APPVERSION      1101
#define IDC_PUBLISHER       1102
#define IDC_COPYRIGHT       1103
#define IDC_DEFAULTDIR      1104
#define IDC_PRIVILEGES      1105
#define IDC_OUTPUT          1106
#define IDC_OUTPUT_BROWSE   1107

// Options page
#define IDC_LICENSE         1200
#define IDC_LICENSE_BROWSE  1201
#define IDC_INFO            1202
#define IDC_INFO_BROWSE     1203
#define IDC_SETUPICON            1204
#define IDC_ICON_BROWSE     1205
#define IDC_ICON_PREVIEW    1206
#define IDC_COLOR_SWATCH    1207
#define IDC_COLOR_PICK      1208
#define IDC_COLOR_DEFAULT   1209
#define IDC_COMPRESSION     1210
#define IDC_UNINSTALLER     1211
#define IDC_ALLOWDIR        1212
#define IDC_SLICESIZE       1213
#define IDC_REGKEY          1214
#define IDC_APPID           1215
#define IDC_LZMALEVEL       1216
#define IDC_LZMADICT        1217
#define IDC_APPURL          1108

// List pages (Files / Shortcuts / Run)
#define IDC_LIST            1300
#define IDC_ADD             1301
#define IDC_ADD_FOLDER      1302
#define IDC_EDIT            1303
#define IDC_REMOVE          1304
#define IDC_UP              1305
#define IDC_DOWN            1306

// Entry editors
#define IDC_E_SOURCE        1400
#define IDC_E_SOURCE_FILE   1401
#define IDC_E_SOURCE_FOLDER 1402
#define IDC_E_DEST          1403
#define IDC_E_RECURSE       1404
#define IDC_E_NAME          1410
#define IDC_E_LOCATION      1411
#define IDC_E_TARGET        1412
#define IDC_E_PARAMS        1413
#define IDC_E_DESC          1414
#define IDC_E_OPTIONAL      1415
#define IDC_E_UNCHECKED     1416
#define IDC_E_WORKDIR       1417
#define IDC_E_WHEN          1430
#define IDC_E_FILENAME      1431
#define IDC_E_WAIT          1432
#define IDC_E_HIDDEN        1433
#define IDC_E_CHECKED       1434
#define IDC_E_SKIPSILENT    1435
#define IDC_E_ASADMIN       1436
#define IDC_E_DESC_LABEL    1437
#define IDC_E_COMPONENTS    1438
#define IDC_E_COMPMODE      1439
#define IDC_E_COMPNOTE      1440
#define IDC_E_CHECK         1441
#define IDC_E_CHECK_INSERT  1442
#define IDC_E_KEEPEXISTING  1443
#define IDC_E_NEVERUNINST   1444
#define IDC_E_ICON          1445
#define IDC_E_ASORIGINAL    1446
// Registry editor
#define IDC_E_ROOT          1450
#define IDC_E_SUBKEY        1451
#define IDC_E_VALTYPE       1452
#define IDC_E_VALNAME       1453
#define IDC_E_VALDATA       1454
#define IDC_E_DELVALUE      1455
#define IDC_E_DELKEYEMPTY   1456
#define IDC_E_DELKEY        1457
#define IDC_E_NOREPLACE     1458
#define IDC_E_DATA_LABEL    1459
// Association editor
#define IDC_E_KIND          1460
#define IDC_E_KEY           1461
#define IDC_E_KEY_LABEL     1462
#define IDC_E_PROGID        1463

// Application page (more)
#define IDC_MINVERSION      1109
#define IDC_ADDTOPATH       1110
// Options page (more)
#define IDC_HARDLINKS       1218

#define IDD_PAGE_REGISTRY   208
#define IDD_PAGE_ASSOCS     209
#define IDD_EDIT_REGISTRY   214
#define IDD_EDIT_ASSOC      215

// Condition "Insert" menu
#define ID_COND_FIRST       41000

// [UninstallDelete] page and editor
#define IDD_PAGE_CLEANUP    216
#define IDD_EDIT_CLEANUP    217
#define IDC_E_DELTYPE       1470
#define IDC_E_DELNAME       1471

// Code signing dialog
#define IDD_SIGNING         218
#define IDC_SIGN_ENABLE     1480
#define IDC_SIGN_CMD        1481
#define IDC_SIGN_NOTE       1482
#define ID_BUILD_SIGNING    40013

// Recent projects (File menu)
#define ID_FILE_MRU_FIRST   40100
#define ID_FILE_MRU_LAST    40107

// Menu commands
#define ID_FILE_NEW         40001
#define ID_FILE_OPEN        40002
#define ID_FILE_SAVE        40003
#define ID_FILE_SAVEAS      40004
#define ID_FILE_EXIT        40005
#define ID_BUILD_BUILD      40010
#define ID_BUILD_TEST       40011
#define ID_BUILD_FOLDER     40012
#define ID_HELP_ABOUT       40020
