#include "mouse.hpp"
#include <adwaita.h>
#include <algorithm>
#include <cmath>
#include <unistd.h>
#include <cerrno>
#include <functional>
#include <iostream>
#include <memory>
#include <thread>
#include <vector>

using namespace mouse;
using std::string;
using std::to_string;
using Names=std::vector<string>;
using Action=std::function<void()>;
using W=GtkWidget*;
static bool smoke=false,didSmoke=false;
static bool demo=false, readonlyMode=false, busy=false, ready=false;
static std::unique_ptr<Device> device;
static Settings base{},draft{};
static Image original{};
static W window,stack,overlay,title,refresh,apply,undo,progress,backup,restore;
static string folder, pendingFile;
static std::vector<Action> syncRows;
static bool syncing=false;
static bool alerted=false;
static bool alertsEnabled=true;
static string muteFile;
static int charge=-1;
static bool charging=false;
static std::thread worker;

static void toast(const string& s){
    adw_toast_overlay_add_toast(ADW_TOAST_OVERLAY(overlay),adw_toast_new(s.c_str()));
}
static string message(const Job& j){
    if(!j.error[0]) return "Мышь выключена или спит. Подвигайте мышью и повторите попытку.";
    gchar* u=g_ucs4_to_utf8(reinterpret_cast<const gunichar*>(j.error),-1,nullptr,nullptr,nullptr);
    string result=u?u:"Ошибка устройства";
    g_free(u);
    if(j.possiblyChanged) result+=" Часть настроек могла измениться. Считайте их повторно.";
    return result;
}
static void update(){
    bool dirty=ready && !(base==draft);
    gtk_widget_set_sensitive(apply,dirty&&!busy&&!readonlyMode);
    gtk_widget_set_sensitive(undo,dirty&&!busy);
    gtk_widget_set_sensitive(refresh,!dirty&&!busy);
    if(ready){
        gtk_widget_set_sensitive(backup,!dirty&&!busy);
        gtk_widget_set_sensitive(restore,!dirty&&!busy&&!readonlyMode);
    }
}
static void hook(W w,const char* signal,Action f){
    auto* a=new Action(std::move(f));
    GCallback cb=G_CALLBACK(+[](GObject*,gpointer p){(*static_cast<Action*>(p))();});
    if(g_str_has_prefix(signal,"notify::"))
        cb=G_CALLBACK(+[](GObject*,GParamSpec*,gpointer p){if(!syncing){(*static_cast<Action*>(p))();update();}});
    g_signal_connect_data(w,signal,cb,a,[](gpointer p,GClosure*){delete static_cast<Action*>(p);},G_CONNECT_DEFAULT);
}
static W button(const char* label,Action f){
    W w=gtk_button_new_with_label(label);
    hook(w,"clicked",std::move(f));
    gtk_widget_set_valign(w,GTK_ALIGN_CENTER);
    return w;
}
static W page(const char* id,const char* label,const char* icon){
    W p=adw_preferences_page_new();
    adw_view_stack_add_titled_with_icon(ADW_VIEW_STACK(stack),p,id,label,icon);
    return p;
}
static W group(W p,const char* label,const char* hint=nullptr){
    W g=adw_preferences_group_new();
    adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(g),label);
    if(hint) adw_preferences_group_set_description(ADW_PREFERENCES_GROUP(g),hint);
    adw_preferences_page_add(ADW_PREFERENCES_PAGE(p),ADW_PREFERENCES_GROUP(g));
    return g;
}
static W row(W g,W w,const string& name){
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(w),name.c_str());
    if(readonlyMode && (ADW_IS_SPIN_ROW(w)||ADW_IS_SWITCH_ROW(w)||ADW_IS_COMBO_ROW(w))) gtk_widget_set_sensitive(w,false);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(g),w);
    return w;
}
static void suffix(W r,W w){
    gtk_widget_set_valign(w,GTK_ALIGN_CENTER);
    adw_action_row_add_suffix(ADW_ACTION_ROW(r),w);
}
static W toggle(W g,const char* name,bool& val){
    W w=row(g,adw_switch_row_new(),name);
    syncRows.push_back([w,&val]{adw_switch_row_set_active(ADW_SWITCH_ROW(w),val);});
    hook(w,"notify::active",[w,&val]{val=adw_switch_row_get_active(ADW_SWITCH_ROW(w));});
    return w;
}
static W spin(W g,const string& name,int& val,int lo,int hi,int step=1,int factor=1){
    W w=row(g,adw_spin_row_new_with_range(lo,hi,step),name);
    adw_spin_row_set_snap_to_ticks(ADW_SPIN_ROW(w),true);
    syncRows.push_back([w,&val,factor]{adw_spin_row_set_value(ADW_SPIN_ROW(w),val*factor);});
    hook(w,"notify::value",[w,&val,factor]{val=std::lround(adw_spin_row_get_value(ADW_SPIN_ROW(w))/factor);});
    return w;
}
static W combo(W g,const char* name,int& val,Names items,int offset=0){
    W w=row(g,adw_combo_row_new(),name);
    auto* m=gtk_string_list_new(nullptr);
    for(auto& s:items) gtk_string_list_append(m,s.c_str());
    adw_combo_row_set_model(ADW_COMBO_ROW(w),G_LIST_MODEL(m));
    g_object_unref(m);
    syncRows.push_back([w,&val,offset]{adw_combo_row_set_selected(ADW_COMBO_ROW(w),val-offset);});
    hook(w,"notify::selected",[w,&val,offset]{val=int(adw_combo_row_get_selected(ADW_COMBO_ROW(w)))+offset;});
    return w;
}
static void color(W r,COLORREF& val){
    auto* d=gtk_color_dialog_new();
    gtk_color_dialog_set_with_alpha(d,false);
    W w=gtk_color_dialog_button_new(d);
    gtk_widget_set_sensitive(w,!readonlyMode);
    suffix(r,w);
    syncRows.push_back([w,&val]{
        GdkRGBA c{(val&255)/255.f,((val>>8)&255)/255.f,((val>>16)&255)/255.f,1};
        gtk_color_dialog_button_set_rgba(GTK_COLOR_DIALOG_BUTTON(w),&c);
    });
    hook(w,"notify::rgba",[w,&val]{
        auto* c=gtk_color_dialog_button_get_rgba(GTK_COLOR_DIALOG_BUTTON(w));
        val=std::lround(c->red*255)|(std::lround(c->green*255)<<8)|(std::lround(c->blue*255)<<16);
    });
}
static void syncControls(){
    syncing=true;
    for(auto& f:syncRows) f();
    syncing=false;
    update();
}
static void run(Operation op);
static void confirm(const char* heading,const char* description,const char* label,Action f){
    auto* d=ADW_ALERT_DIALOG(adw_alert_dialog_new(heading,description));
    adw_alert_dialog_add_responses(d,"cancel","Отмена","ok",label,nullptr);
    adw_alert_dialog_set_close_response(d,"cancel");
    adw_alert_dialog_set_default_response(d,"cancel");
    adw_alert_dialog_set_response_appearance(d,"ok",ADW_RESPONSE_SUGGESTED);
    g_signal_connect_data(d,"response",G_CALLBACK(+[](AdwAlertDialog*,const char* id,gpointer p){
        if(g_str_equal(id,"ok")) (*static_cast<Action*>(p))();
    }),new Action(std::move(f)),[](gpointer p,GClosure*){delete static_cast<Action*>(p);},G_CONNECT_DEFAULT);
    adw_dialog_present(ADW_DIALOG(d),window);
}
static void selectBackup(){
    auto* dialog=gtk_file_dialog_new();
    auto* dir=g_file_new_for_path(folder.c_str());
    gtk_file_dialog_set_initial_folder(dialog,dir);
    g_object_unref(dir);
    gtk_file_dialog_open(dialog,GTK_WINDOW(window),nullptr,[](GObject* obj,GAsyncResult* res,gpointer){
        GFile* file=gtk_file_dialog_open_finish(GTK_FILE_DIALOG(obj),res,nullptr);
        if(!file) return;
        char* path=g_file_get_path(file);
        g_object_unref(file);
        if(!path){toast("Выберите локальный файл");return;}
        pendingFile=path;
        g_free(path);
        confirm("Восстановить настройки?","Используйте копию только от своей Phantom Pro Nordic. Назначения кнопок заменятся, макросы останутся прежними.","Восстановить",[]{run(Operation::restore);});
    },nullptr);
    g_object_unref(dialog);
}
static void buildPages(){
    auto& s=draft;
    W p=page("dpi","Сенсор","input-mouse-symbolic");
    W g=group(p,"Сенсор PAW3395");
    W rate=combo(g,"Частота опроса",s.pollingIndex,{"125 Гц","250 Гц","500 Гц","1000 Гц","2000 Гц","4000 Гц"});
    combo(g,"Высота отрыва",s.lodMm,{"1 мм","2 мм"},1);
    W hp=toggle(g,"Высокая производительность",s.highPerformance);
    adw_action_row_set_subtitle(ADW_ACTION_ROW(hp),"Режим HP доступен до 1000 Гц");
    auto limit=[hp]{gtk_widget_set_sensitive(hp,!readonlyMode && draft.pollingIndex<4);};
    syncRows.push_back(limit);
    hook(rate,"notify::selected",limit);
    g=group(p,"Чувствительность","Выберите активную ступень и цвет индикатора. Шаг составляет 50 DPI.");
    W count=spin(g,"Количество ступеней",s.count,1,std::max(6,s.count));
    W active=row(g,adw_spin_row_new_with_range(1,8,1),"Активная ступень");
    hook(active,"notify::value",[active]{draft.active=int(adw_spin_row_get_value(ADW_SPIN_ROW(active)))-1;});
    std::array<W,slots> rows{};
    for(int i=0;i<slots;i++){
        rows[i]=spin(g,"Ступень "+to_string(i+1)+" · DPI",s.dpi[i],50,26000,50);
        color(rows[i],s.colors[i]);
    }
    auto bounds=[rows,active]{
        draft.active=std::min(draft.active,draft.count-1);
        adw_spin_row_set_range(ADW_SPIN_ROW(active),1,draft.count);
        adw_spin_row_set_value(ADW_SPIN_ROW(active),draft.active+1);
        for(int i=0;i<slots;i++) gtk_widget_set_visible(rows[i],i<draft.count);
    };
    syncRows.push_back(bounds);
    hook(count,"notify::value",bounds);
    g=group(p,"Обработка движения");
    toggle(g,"Motion Sync",s.motionSync);
    toggle(g,"Угловая привязка",s.angleSnap);
    toggle(g,"Сглаживание",s.rippleControl);

    p=page("click","Кнопки","input-keyboard-symbolic");
    g=group(p,"Нажатия","Увеличьте задержку, если мышь регистрирует лишние клики.");
    spin(g,"Подавление дребезга, мс",s.debounceMs,0,20);
    W pad=button("Нажмите для проверки",[]{});
    gtk_widget_add_css_class(pad,"pill");
    static int clicks=0;
    static gint64 last=0;
    hook(pad,"clicked",[pad]{
        auto now=g_get_monotonic_time();
        string label="Нажатий — "+to_string(++clicks);
        if(last) label+="  ·  "+to_string((now-last)/1000)+" мс";
        last=now;
        gtk_button_set_label(GTK_BUTTON(pad),label.c_str());
    });
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group(p,"Тест кликов")),pad);
    g=group(p,"Назначения","Левая кнопка закреплена. Для остальных выберите действие и нажмите «Применить».");
    static Names names={"Левая кнопка","Правая кнопка","Нажатие колеса","Назад","Вперёд","Смена DPI"};
    static int selections[buttonCount];
    for(int i=0;i<buttonCount;i++){
        Names choices=names;
        choices.push_back("Как на устройстве");
        syncRows.push_back([i]{
            selections[i]=buttonCount;
            for(int j=0;j<buttonCount;j++)
                if(draft.buttons[i]==defaultButtonBinding(j)) selections[i]=j;
        });
        W selector=combo(g,names[i].c_str(),selections[i],choices);
        if(i==0) gtk_widget_set_sensitive(selector,false);
        syncRows.push_back([i,selector]{
            auto b=base.buttons[i];
            string text;
            if(b.type==keyTypeMacro) text="На устройстве — макрос "+to_string(b.param1+1);
            adw_action_row_set_subtitle(ADW_ACTION_ROW(selector),text.c_str());
        });
        hook(selector,"notify::selected",[i,selector]{
            auto index=adw_combo_row_get_selected(ADW_COMBO_ROW(selector));
            draft.buttons[i]=index<buttonCount ? defaultButtonBinding(index) : base.buttons[i];
        });
    }
    p=page("led","Подсветка","weather-clear-symbolic");
    g=group(p,"Подсветка корпуса");
    combo(g,"Эффект",s.ledMode,{"Выключено","Радуга","Дыхание","Статика","Неон","Пульсация","Поток"});
    color(row(g,adw_action_row_new(),"Цвет"),s.ledColor);
    spin(g,"Яркость",s.ledBrightness,1,10);
    spin(g,"Скорость",s.ledSpeed,1,10);
    toggle(g,"Гасить при движении",s.ledOffWhenMoving);
    spin(g,"Отключить через, с",s.lightsUnits,10,2550,10,10);
    combo(group(p,"Индикатор DPI"),"Эффект",s.dpiEffect,{"Выключено","Статика","Мигание"});

    p=page("system","Устройство","preferences-system-symbolic");
    g=group(p,"Ресивер 2,4 ГГц");
    W range=toggle(g,"Увеличенная дальность",s.longRangeMode);
    W led=combo(g,"Индикатор",s.dongleLedMode,{"Частота","Заряд","Низкий заряд"},1);
    syncRows.push_back([range,led]{
        gtk_widget_set_sensitive(range,!readonlyMode && draft.longRangeSupported);
        gtk_widget_set_sensitive(led,!readonlyMode && draft.dongleLedSupported);
    });
    g=group(p,"Питание");
    if(!demo && !readonlyMode){
        W alert=toggle(g,"Уведомлять при заряде ниже 15 %",alertsEnabled);
        adw_action_row_set_subtitle(ADW_ACTION_ROW(alert),"Пока приложение открыто. Настройка сохраняется сразу.");
        hook(alert,"notify::active",[]{
            g_mkdir_with_parents(folder.c_str(),0700);
            if(alertsEnabled){
                if(unlink(muteFile.c_str())!=0 && errno!=ENOENT) toast("Не удалось сохранить выбор");
            }else if(!g_file_set_contents(muteFile.c_str(),"1",1,nullptr)) toast("Не удалось сохранить выбор");
        });
    }
    toggle(g,"Peak Performance",s.peakEnabled);
    spin(g,"Длительность, с",s.peakUnits,10,2550,10,10);
    g=group(p,"Резервные копии","192 байта EEPROM, включая назначения кнопок. Макросы и настройки ресивера хранятся отдельно.");
    backup=button("Сохранить",[]{run(Operation::backup);});
    restore=button("Выбрать файл…",selectBackup);
    suffix(row(g,adw_action_row_new(),"Создать копию"),backup);
    suffix(row(g,adw_action_row_new(),"Восстановить"),restore);
    W open=button("Открыть",[]{
        g_mkdir_with_parents(folder.c_str(),0700);
        auto* dir=g_file_new_for_path(folder.c_str());
        auto* launcher=gtk_file_launcher_new(dir);
        gtk_file_launcher_launch(launcher,GTK_WINDOW(window),nullptr,nullptr,nullptr);
        g_object_unref(launcher);g_object_unref(dir);
    });
    suffix(row(g,adw_action_row_new(),"Папка копий"),open);
}
static W body,header,bar;
static void showCharge(const Job& j){
    if(j.operation==Operation::refresh) charge=-1;
    if(j.percent>=0){charge=j.percent;charging=j.charging;}
    string label=demo?"Деморежим":readonlyMode?"Только чтение":"Phantom Pro Nordic";
    if(charge>=0) label+="  ·  "+to_string(charge)+" %"+(charging?" ⚡":"");
    gtk_label_set_text(GTK_LABEL(title),label.c_str());
    if(demo || readonlyMode || j.percent<0) return;
    if(j.percent>20) alerted=false;
    if(!alertsEnabled || alerted || j.charging || j.percent>=15) return;
    auto* note=g_notification_new("Низкий заряд мыши");
    string bodyText="Phantom Pro Nordic · "+to_string(j.percent)+" %. Подключите кабель для зарядки.";
    g_notification_set_body(note,bodyText.c_str());
    g_application_send_notification(g_application_get_default(),"low-battery",note);
    g_object_unref(note);
    toast(bodyText);
    alerted=true;
}
static void finish(Job& j){
    busy=false;
    if(j.operation==Operation::battery){
        if(j.successful && j.online) showCharge(j);
        update();
        return;
    }
    gtk_spinner_stop(GTK_SPINNER(progress));
    gtk_widget_set_sensitive(body,true);
    if(!j.successful||!j.online||!j.hasSettings){
        if(smoke){gtk_window_destroy(GTK_WINDOW(window));return;}
        string error=message(j);
        if(!ready||j.possiblyChanged){
            ready=false;
            syncRows.clear();
            adw_view_switcher_set_stack(ADW_VIEW_SWITCHER(header),nullptr);
            gtk_widget_set_visible(header,false);
            gtk_widget_set_visible(bar,false);
            W status=adw_status_page_new();
            adw_status_page_set_icon_name(ADW_STATUS_PAGE(status),"input-mouse-symbolic");
            adw_status_page_set_title(ADW_STATUS_PAGE(status),j.possiblyChanged?"Проверьте настройки":"Нет связи с мышью");
            adw_status_page_set_description(ADW_STATUS_PAGE(status),error.c_str());
            adw_status_page_set_child(ADW_STATUS_PAGE(status),button("Повторить",[]{run(Operation::refresh);}));
            adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(body),status);
        }else toast(error);
        update();return;
    }
    showCharge(j);
    original=j.image;
    base=draft=j.settings;
    if(!ready){
        stack=adw_view_stack_new();
        buildPages();
        adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(body),stack);
        adw_view_switcher_set_stack(ADW_VIEW_SWITCHER(header),ADW_VIEW_STACK(stack));
        gtk_widget_set_visible(header,true);
        gtk_widget_set_visible(bar,true);
        ready=true;
    }
    syncControls();
    if(smoke){
        if(j.operation==Operation::refresh){
            draft.debounceMs=(base.debounceMs+1)%21;
            syncControls();
            run(Operation::applyBatch);
        }else{
            didSmoke=j.successful && j.image[debounce]==draft.debounceMs;
            gtk_window_destroy(GTK_WINDOW(window));return;
        }
    }
    if(j.operation==Operation::backup) toast("Резервная копия сохранена");
    if(j.operation==Operation::applyBatch||j.operation==Operation::restore)
        toast(demo?"Изменения применены в симуляторе":"Настройки записаны и перечитаны");
}
static void run(Operation op){
    if(busy) return;
    busy=true;
    update();
    if(op!=Operation::battery){
        gtk_spinner_start(GTK_SPINNER(progress));
        gtk_widget_set_sensitive(body,false);
    }
    auto* j=new Job{op};
    j->loadMacros=false;
    j->baseSettings=base;
    j->targetSettings=draft;
    j->followActiveStage=base.active==draft.active;
    j->path=pendingFile;
    worker=std::thread([j]{
        bool write=j->operation==Operation::applyBatch||j->operation==Operation::restore;
        bool proceed=true;
        if(write||j->operation==Operation::backup){
            g_mkdir_with_parents(folder.c_str(),0700);
            string file=folder+"/"+(demo?"demo-":"phantom-")+to_string(g_get_real_time())+".bin";
            if(write){
                Job copy{Operation::backup};
                copy.path=file;
                copy.loadMacros=false;
                device->run(copy);
                if(!copy.successful||!copy.online||!copy.hasImage){
                    *j=copy;proceed=false;
                }else if(copy.image!=original){
                    std::wcscpy(j->error,L"Настройки мыши изменились. Отмените правки и обновите данные.");
                    proceed=false;
                }
            }else j->path=file;
        }
        if(proceed) device->run(*j);
        g_idle_add(+[](gpointer data)->gboolean{
            worker.join();
            auto* result=static_cast<Job*>(data);
            finish(*result);
            delete result;
            return G_SOURCE_REMOVE;
        },j);
    });
}
static void activate(GtkApplication* app,gpointer){
    if(window){gtk_window_present(GTK_WINDOW(window));return;}
    window=adw_application_window_new(app);
    gtk_window_set_title(GTK_WINDOW(window),"Phantom Pro Nordic");
    gtk_window_set_default_size(GTK_WINDOW(window),760,730);
    gtk_widget_set_size_request(window,560,440);
    overlay=adw_toast_overlay_new();
    adw_application_window_set_content(ADW_APPLICATION_WINDOW(window),overlay);
    body=adw_toolbar_view_new();
    adw_toast_overlay_set_child(ADW_TOAST_OVERLAY(overlay),body);
    W top=adw_header_bar_new();
    adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(body),top);
    header=adw_view_switcher_new();
    adw_view_switcher_set_policy(ADW_VIEW_SWITCHER(header),ADW_VIEW_SWITCHER_POLICY_NARROW);
    adw_header_bar_set_title_widget(ADW_HEADER_BAR(top),header);
    gtk_widget_set_visible(header,false);
    refresh=gtk_button_new_from_icon_name("view-refresh-symbolic");
    gtk_widget_set_tooltip_text(refresh,"Считать настройки мыши");
    hook(refresh,"clicked",[]{run(Operation::refresh);});
    adw_header_bar_pack_start(ADW_HEADER_BAR(top),refresh);
    progress=gtk_spinner_new();
    adw_header_bar_pack_end(ADW_HEADER_BAR(top),progress);
    bar=gtk_action_bar_new();
    adw_toolbar_view_add_bottom_bar(ADW_TOOLBAR_VIEW(body),bar);
    gtk_widget_set_visible(bar,false);
    title=gtk_label_new("");
    gtk_widget_add_css_class(title,"dim-label");
    gtk_action_bar_pack_start(GTK_ACTION_BAR(bar),title);
    undo=button("Отменить",[]{draft=base;syncControls();});
    apply=button("Применить",[]{
        if(demo) run(Operation::applyBatch);
        else confirm("Записать изменения?","Программа сохранит копию EEPROM и запишет настройки. Не отключайте ресивер до завершения.","Применить",[]{run(Operation::applyBatch);});
    });
    gtk_widget_add_css_class(apply,"suggested-action");
    gtk_action_bar_pack_end(GTK_ACTION_BAR(bar),apply);
    gtk_action_bar_pack_end(GTK_ACTION_BAR(bar),undo);
    g_signal_connect(window,"close-request",G_CALLBACK(+[](GtkWindow*,gpointer)->gboolean{
        if(busy) return true;
        if(ready&&draft!=base){
            confirm("Закрыть без сохранения?","Изменения будут потеряны.","Закрыть",[]{gtk_window_destroy(GTK_WINDOW(window));});
            return true;
        }
        return false;
    }),nullptr);
    gtk_window_present(GTK_WINDOW(window));
    if(!demo && !readonlyMode){
        g_timeout_add_seconds(60,[](gpointer)->gboolean{
            if(ready && !busy && alertsEnabled) run(Operation::battery);
            return G_SOURCE_CONTINUE;
        },nullptr);
    }
    run(Operation::refresh);
}
int main(int argc,char** argv){
    if(argc==2 && string(argv[1])=="--diagnose"){
        if(hid_init()!=0) return 20;
        int rc=diagnose();
        hid_exit();
        return rc;
    }
    bool check=false;
    for(int i=1;i<argc;i++){
        string a=argv[i];
        if(a=="--self-test"){int rc=selfTest();std::cout<<"Self-test: "<<rc<<"\n";return rc;}
        if(a=="--ui-test") smoke=demo=true;
        else if(a=="--demo") demo=true;
        else if(a=="--read-only") readonlyMode=true;
        else if(a=="--check-hid") check=readonlyMode=true;
        else {std::cout<<"phantom-nordic [--diagnose] [--demo] [--read-only] [--check-hid] [--self-test]\n";return a=="--help"?0:2;}
    }
    if(!demo&&hid_init()!=0) return 20;
    device=std::make_unique<Device>(demo,readonlyMode);
    folder=string(g_get_user_data_dir())+"/phantom-nordic/"+(demo?"demo":"backups");
    muteFile=folder+"/../mute-low-battery";
    alertsEnabled=!g_file_test(muteFile.c_str(),G_FILE_TEST_EXISTS);
    if(check){
        Job j{Operation::refresh};
        j.loadMacros=false;
        device->run(j);
        if(!demo) hid_exit();
        if(!j.successful||!j.online){std::cerr<<message(j)<<"\n";return !j.statusKnown?20:!j.online?21:22;}
        std::cout<<(demo?"DEMO":"USB")<<" | "<<j.image.size()<<" bytes | "<<j.settings.dpi[j.settings.active]<<" DPI | "<<hertz[j.settings.pollingIndex]<<" Hz | "<<j.percent<<"%\n";
        return 0;
    }
    auto* app=adw_application_new(demo?"io.github.phantom.Nordic.Demo":readonlyMode?"io.github.phantom.Nordic.Reader":"io.github.phantom.Nordic",G_APPLICATION_DEFAULT_FLAGS);
    g_signal_connect(app,"activate",G_CALLBACK(activate),nullptr);
    int status=g_application_run(G_APPLICATION(app),1,argv);
    if(worker.joinable())worker.join();
    g_object_unref(app);
    if(!demo)hid_exit();
    return smoke&&!didSmoke?23:status;
}
