from flask import Flask, request, jsonify, send_from_directory, session, redirect, url_for
from flask_cors import CORS
import sqlite3  # 替换pymysql
import os
import datetime
import uuid
from dotenv import load_dotenv 
from datetime import datetime

from werkzeug.security import generate_password_hash, check_password_hash  # 密码哈希
import secrets  # 生成安全的Session密钥

# 加载环境变量
load_dotenv()  

app = Flask(__name__)
CORS(app, resources={r"/*": {"origins": "*", "methods": ["GET", "POST", "DELETE"]}})

app.secret_key = secrets.token_hex(16)  # 生成16位随机密钥（生产环境可写死在.env中）
app.config['SESSION_TYPE'] = 'filesystem'  # Session存储在本地文件（树莓派适用）
app.config['PERMANENT_SESSION_LIFETIME'] = __import__('datetime').timedelta(hours=2)  # Session有效期2小时

# 从环境变量获取配置
UPLOAD_FOLDER = os.getenv('UPLOAD_FOLDER')
SQLITE_DB_PATH = os.getenv('SQLITE_DB_PATH')
USER_DB_PATH = os.getenv('USER_DB_PATH', '/home/ming/camarra/user_db.sqlite')  # 默认路径
ALLOWED_EXTENSIONS = {'jpg', 'jpeg', 'png'}

# 确保图片目录存在
os.makedirs(UPLOAD_FOLDER, exist_ok=True)

# 初始化数据库（确保表存在）
def init_db():
    # 连接SQLite数据库（如果不存在会自动创建）
    conn = sqlite3.connect(SQLITE_DB_PATH)
    try:
        cursor = conn.cursor()
        # 创建records表（如果不存在）
        cursor.execute('''
        CREATE TABLE IF NOT EXISTS `records` (
          `id` INTEGER PRIMARY KEY AUTOINCREMENT,
          `event_type` TEXT NOT NULL,
          `timestamp` DATETIME NOT NULL,
          `image_path` TEXT NOT NULL
        );
        ''')
        conn.commit()
    finally:
        conn.close()

def init_user_db():
    conn = sqlite3.connect(USER_DB_PATH)
    try:
        cursor = conn.cursor()
        # 创建users表：id（主键）、username（唯一）、password（哈希值）、create_time（注册时间）
        cursor.execute('''
        CREATE TABLE IF NOT EXISTS `users` (
          `id` INTEGER PRIMARY KEY AUTOINCREMENT,
          `username` TEXT NOT NULL UNIQUE,  
          `password` TEXT NOT NULL,         
          `create_time` DATETIME NOT NULL   
        );
        ''')
        conn.commit()
    finally:
        conn.close()

def login_required(f):
    def wrapper(*args, **kwargs):
        # 检查Session中是否有已登录的用户名
        if 'username' not in session:
            # 前端页面请求则跳转登录页，API请求则返回401未授权
            if request.path.startswith('/api/'):
                return jsonify({'error': '请先登录'}), 401
            else:
                return redirect(url_for('login_page'))  # 跳转登录页
        return f(*args, **kwargs)
    wrapper.__name__ = f.__name__  # 修复Flask装饰器名称冲突问题
    return wrapper

# 检查文件类型
def allowed_file(filename):
    return '.' in filename and filename.rsplit('.', 1)[1].lower() in ALLOWED_EXTENSIONS

# 接收ESP32上传的图片并存储
@app.route('/api/upload', methods=['POST'])
def upload_file():
    if 'event_type' not in request.form:
        return jsonify({'error': '缺少事件类型'}), 400
    event_type = request.form['event_type']
    if event_type not in ['deposit', 'takeout', 'continuous']:
        return jsonify({'error': '无效事件类型'}), 400

    if 'image' not in request.files:
        return jsonify({'error': '无图片文件'}), 400
    file = request.files['image']
    if file.filename == '':
        return jsonify({'error': '未选择文件'}), 400

    if file and allowed_file(file.filename):
        # 生成唯一文件名（避免重复）
        filename = f"{uuid.uuid4()}.jpg"
        # 保存图片到树莓派本地目录
        file.save(os.path.join(UPLOAD_FOLDER, filename))

        # 写入SQLite数据库
        conn = sqlite3.connect(SQLITE_DB_PATH)
        try:
            cursor = conn.cursor()
            # SQLite使用CURRENT_TIMESTAMP获取当前时间
            sql = "INSERT INTO `records` (`event_type`, `timestamp`, `image_path`) VALUES (?, ?, ?)"
            # 获取当前本地时间
            current_time = datetime.now().strftime('%Y-%m-%d %H:%M:%S')
            cursor.execute(sql, (event_type, current_time, filename))
            #cursor.execute(sql, (event_type, filename))
            conn.commit()
            return jsonify({'status': 'success'})
        except Exception as e:
            return jsonify({'error': f'数据库错误: {str(e)}'}), 500
        finally:
            conn.close()

# 提供图片访问（通过树莓派IP+路径）
@app.route('/images/<filename>')
def get_image(filename):
    return send_from_directory(UPLOAD_FOLDER, filename)

# 获取历史记录（供网页展示）
@app.route('/api/records', methods=['GET'])
@login_required
def get_records():
    conn = sqlite3.connect(SQLITE_DB_PATH)
    try:
        conn.row_factory = sqlite3.Row  # 使查询结果可以通过列名访问
        cursor = conn.cursor()
        
        # 添加分页和筛选功能
        page = request.args.get('page', 1, type=int)
        per_page = request.args.get('per_page', 10, type=int)
        event_type = request.args.get('type', 'all')
        filter_date = request.args.get('date', '')
        
        # 构建查询条件
        where_clause = []
        params = []
        
        if event_type != 'all':
            where_clause.append("event_type = ?")
            params.append(event_type)
        
        if filter_date:
            where_clause.append("DATE(timestamp) = ?")
            params.append(filter_date)
        
        # 计算偏移量
        offset = (page - 1) * per_page
        
        # 构建查询
        base_sql = "SELECT * FROM `records`"
        count_sql = "SELECT COUNT(*) as total FROM `records`"
        
        if where_clause:
            base_sql += " WHERE " + " AND ".join(where_clause)
            count_sql += " WHERE " + " AND ".join(where_clause)
        
        base_sql += " ORDER BY `timestamp` DESC LIMIT ? OFFSET ?"
        # 分页参数直接加入 params（无需单独拆分）
        count_params = params.copy()  # 统计查询只用筛选参数
        params.append(per_page)       # 分页-每页条数
        params.append(offset)         # 分页-偏移量
        
        # 执行查询（核心修复：无参数时传空元组，而非 None）
        # 计算总数
        if count_params:
            cursor.execute(count_sql, count_params)
        else:
            cursor.execute(count_sql)  # 无筛选条件时不带参数
        total = cursor.fetchone()['total']
        
        # 获取记录（参数列表直接传递，确保是元组类型）
        cursor.execute(base_sql, tuple(params))
        records = [dict(row) for row in cursor.fetchall()]  # 转换为字典列表
        
        # 生成图片URL
        server_ip = os.getenv('SERVER_IP')
        server_port = os.getenv('SERVER_PORT')
        for record in records:
            record['image_url'] = f"http://{server_ip}:{server_port}/images/{record['image_path']}"
        
        return jsonify({
            'records': records,
            'total': total,
            'page': page,
            'per_page': per_page
        })
    finally:
        conn.close()

@app.route('/api/records/batch', methods=['DELETE'])
@login_required
def batch_delete_records():
    data = request.get_json()
    if not data or 'ids' not in data or not isinstance(data['ids'], list):
        return jsonify({'error': '无效的请求参数'}), 400
    
    ids = [int(id) for id in data['ids'] if str(id).isdigit()]
    if not ids:
        return jsonify({'error': '没有有效的记录ID'}), 400
    
    conn = sqlite3.connect(SQLITE_DB_PATH)
    try:
        cursor = conn.cursor()
        # 获取所有要删除的图片路径
        placeholders = ', '.join('?' for _ in ids)
        cursor.execute(f"SELECT image_path FROM records WHERE id IN ({placeholders})", ids)
        image_paths = [row[0] for row in cursor.fetchall()]
        
        # 批量删除记录
        cursor.execute(f"DELETE FROM records WHERE id IN ({placeholders})", ids)
        conn.commit()
        
        # 删除对应的图片文件
        for image_path in image_paths:
            full_path = os.path.join(UPLOAD_FOLDER, image_path)
            if os.path.exists(full_path):
                os.remove(full_path)
                
        return jsonify({
            'status': 'success',
            'deleted_count': len(ids)
        })
    except Exception as e:
        return jsonify({'error': f'删除失败: {str(e)}'}), 500
    finally:
        conn.close()

# 统计接口
@app.route('/api/statistics', methods=['GET'])
@login_required
def get_statistics():
    # 第一步：增加全局异常捕获，避免接口崩溃
    try:
        # 第二步：连接数据库（确保路径正确）
        conn = sqlite3.connect(SQLITE_DB_PATH)
        conn.row_factory = sqlite3.Row  # 让返回结果能通过列名访问（如 row['count']）
        cursor = conn.cursor()
        
        # 第三步：计算今日时间范围（精确到秒，确保筛选正确）
        today = datetime.now().strftime('%Y-%m-%d')
        today_start = f"{today} 00:00:00"
        today_end = f"{today} 23:59:59"
        
        # 1. 查询今日存入数量（仅筛选 deposit 类型）
        cursor.execute("""
            SELECT COUNT(*) as count 
            FROM records 
            WHERE event_type = 'deposit' 
              AND strftime('%Y-%m-%d', timestamp) = ?
        """, (today,))
        today_deposits = cursor.fetchone()['count']
        
        # 2. 查询今日取出数量（仅筛选 takeout 类型）
        cursor.execute("""
            SELECT COUNT(*) as count 
            FROM records 
            WHERE event_type = 'takeout' 
              AND strftime('%Y-%m-%d', timestamp) = ?
        """, (today,))
        today_takeouts = cursor.fetchone()['count']
        
        # 3. 查询总记录数（移除冗余的空值判断，避免筛选失效）
        cursor.execute("SELECT COUNT(*) as count FROM records")
        total_records = cursor.fetchone()['count']
        
        # 第四步：关闭数据库连接，返回正确格式的JSON
        conn.close()
        return jsonify({
            'code': 200,  # 200 = 成功，方便前端判断
            'data': {
                'today_deposits': today_deposits,
                'today_takeouts': today_takeouts,
                'total_records': total_records,
                'today_date': today
            }
        })
    # 第五步：捕获所有异常，返回错误信息
    except Exception as e:
        return jsonify({
            'code': 500,  # 500 = 服务器错误
            'error': f'统计接口出错: {str(e)}'  # 显示具体错误（如数据库路径错）
        }), 500
        
# 添加删除记录的API
@app.route('/api/records/<int:record_id>', methods=['DELETE'])
@login_required
def delete_record(record_id):
    conn = sqlite3.connect(SQLITE_DB_PATH)
    try:
        cursor = conn.cursor()
        # 先获取图片路径
        cursor.execute("SELECT image_path FROM records WHERE id = ?", (record_id,))
        result = cursor.fetchone()
        if not result:
            return jsonify({'error': '记录不存在'}), 404
            
        image_path = result[0]
        # 删除记录
        cursor.execute("DELETE FROM records WHERE id = ?", (record_id,))
        conn.commit()
        
        # 删除对应的图片文件
        full_path = os.path.join(UPLOAD_FOLDER, image_path)
        if os.path.exists(full_path):
            os.remove(full_path)
            
        return jsonify({'status': 'success'})
    except Exception as e:
        return jsonify({'error': f'删除失败: {str(e)}'}), 500
    finally:
        conn.close()

# 用户注册接口（接收前端JSON请求）
@app.route('/api/auth/register', methods=['POST'])
def user_register():
    data = request.get_json()
    # 1. 验证请求参数完整性
    if not all(key in data for key in ['username', 'password']):
        return jsonify({'error': '用户名和密码不能为空'}), 400
    
    username = data['username'].strip()
    password = data['password'].strip()
    
    # 2. 验证用户名长度（避免过短或过长）
    if len(username) < 3 or len(username) > 20:
        return jsonify({'error': '用户名长度需在3-20字符之间'}), 400
    # 3. 验证密码强度（可选，基础安全要求）
    if len(password) < 6:
        return jsonify({'error': '密码长度不能少于6位'}), 400
    
    # 4. 连接用户数据库，插入新用户（密码加密）
    conn = sqlite3.connect(USER_DB_PATH)
    try:
        cursor = conn.cursor()
        # 检查用户名是否已存在
        cursor.execute("SELECT * FROM users WHERE username = ?", (username,))
        if cursor.fetchone():
            return jsonify({'error': '用户名已存在，请更换'}), 400
        
        # 密码加密（使用sha256算法，加盐处理）
        hashed_pwd = generate_password_hash(password, method='pbkdf2:sha256')
        # 插入用户数据（包含注册时间）
        create_time = datetime.now().strftime('%Y-%m-%d %H:%M:%S')
        cursor.execute(
            "INSERT INTO users (username, password, create_time) VALUES (?, ?, ?)",
            (username, hashed_pwd, create_time)
        )
        conn.commit()
        return jsonify({'status': 'success', 'message': '注册成功，请登录'}), 201
    
    except Exception as e:
        return jsonify({'error': f'注册失败：{str(e)}'}), 500
    finally:
        conn.close()

# 获取当前登录用户信息（供web.html显示用户名）
@app.route('/api/auth/me', methods=['GET'])
@login_required  # 仅登录用户可访问
def get_current_user():
    # Session中已存储登录用户名，直接返回
    return jsonify({
        'status': 'success',
        'username': session['username']  # 返回当前登录的用户名
    })

@app.route('/api/auth/login', methods=['POST'])
def user_login():
    data = request.get_json()
    # 1. 验证请求参数
    if not all(key in data for key in ['username', 'password']):
        return jsonify({'error': '用户名和密码不能为空'}), 400
    
    username = data['username'].strip()
    password = data['password'].strip()
    
    # 2. 连接用户数据库，验证用户
    conn = sqlite3.connect(USER_DB_PATH)
    try:
        cursor = conn.cursor()
        # 查询用户信息
        cursor.execute("SELECT * FROM users WHERE username = ?", (username,))
        user = cursor.fetchone()
        
        # 3. 验证用户是否存在 + 密码是否正确
        if not user or not check_password_hash(user[2], password):  # user[2]是password字段（哈希值）
            return jsonify({'error': '用户名或密码错误'}), 401
        
        # 4. 登录成功：创建Session（存储用户名，标记登录状态）
        session['username'] = username  # Session中保存用户名
        session.permanent = True  # 启用持久化Session（按配置有效期2小时）
        return jsonify({'status': 'success', 'message': '登录成功', 'username': username}), 200
    
    except Exception as e:
        return jsonify({'error': f'登录失败：{str(e)}'}), 500
    finally:
        conn.close()

@app.route('/api/auth/logout', methods=['POST'])
@login_required  # 仅登录用户可访问
def user_logout():
    # 清除Session中的用户名（销毁登录状态）
    session.pop('username', None)
    return jsonify({'status': 'success', 'message': '已成功登出'}), 200

@app.route('/login')
def login_page():
    # 若已登录，直接跳转主页
    if 'username' in session:
        return redirect(url_for('index'))
    # 返回登录页面HTML（后续创建login.html）
    return send_from_directory('/home/ming/camarra', 'login.html')

# 注册页面路由
@app.route('/register')
def register_page():
    # 若已登录，直接跳转主页
    if 'username' in session:
        return redirect(url_for('index'))
    # 返回注册页面HTML（后续创建register.html）
    return send_from_directory('/home/ming/camarra', 'register.html')

# 主页（提供网页访问）
@app.route('/')
@login_required
def index():
    return send_from_directory('/home/ming/camarra', 'web.html')  # 你的HTML文件路径

if __name__ == '__main__':
    init_db()
    init_user_db()
    app.run(host='0.0.0.0', port=9999, debug=True)  # 树莓派作为Web服务器，监听9999端口